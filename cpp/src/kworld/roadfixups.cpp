#include "kworld/roadfixups.hpp"

#include "kworld/error.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include "kutil/executable.hpp"

#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <system_error>

namespace kworld {

namespace {

constexpr int kVersion = 2; // the newest format this build reads and writes; version 1 files (move / insert / delete / mark) stay valid
constexpr double kGuard = 0.5;     // xz tolerance of the old_x / old_z guard (the writer rounds to 0.01)
constexpr double kPairGuard = 150.0; // xz tolerance of the second marker of a merge_node / the run ends of a share_run (a chain of repeats drifts)
constexpr const char* kHeaderV1 = "road\top\tindex\tx\ty\tz\told_x\told_z\tstatus\tnote";
constexpr const char* kHeaderV2 = "road\top\tindex\t(columns by op: docs/formats/ROAD_FIXUPS.md)\tstatus\tnote";

bool isV2Op(FixupOp op) { return op != FixupOp::Move && op != FixupOp::Insert && op != FixupOp::Delete && op != FixupOp::Mark; }

// Columns between `index` and `status`, per op.
std::size_t opColumns(FixupOp op)
{
	switch (op)
	{
	case FixupOp::MergeNode: return 4;     // road_b index_b x z
	case FixupOp::SplitAt: return 4;       // x y z junction
	case FixupOp::ShareRun: return 7;      // index_end road_b index_b index_b_end rev junction junction_end
	case FixupOp::ReconnectEnd: return 2;  // end junction
	case FixupOp::Veto: return 4;          // vetoed_op road_b index_b end
	default: return 5;                     // x y z old_x old_z
	}
}

std::vector<std::string_view> split(std::string_view line)
{
	std::vector<std::string_view> cells;
	for (std::size_t from = 0;;)
	{
		const std::size_t tab = line.find('\t', from);
		cells.push_back(line.substr(from, tab == std::string_view::npos ? tab : tab - from));
		if (tab == std::string_view::npos)
			return cells;
		from = tab + 1;
	}
}

[[noreturn]] void fail(int lineNo, const std::string& what) { throw Error("road fixups: line " + std::to_string(lineNo) + ": " + what); }

double number(std::string_view cell, int lineNo, const char* column)
{
	const std::string text(cell);
	char* tail = nullptr;
	const double value = std::strtod(text.c_str(), &tail);
	if (text.empty() || *tail != '\0' || !std::isfinite(value))
		fail(lineNo, std::string("bad number in column ") + column + ": '" + text + "'");
	return value;
}

int whole(std::string_view cell, int lineNo, const char* column)
{
	const double value = number(cell, lineNo, column);
	if (value != std::floor(value) || std::fabs(value) > 2147483647.0)
		fail(lineNo, std::string("column ") + column + " is not a whole number: '" + std::string(cell) + "'");
	return static_cast<int>(value);
}

double polyline(const std::vector<RoadNetwork::Marker>& m)
{
	double len = 0.0;
	for (std::size_t i = 0; i + 1 < m.size(); ++i)
		len += std::hypot(m[i + 1].x - m[i].x, m[i + 1].z - m[i].z);
	return len;
}

std::uint64_t fnv(std::string_view bytes)
{
	std::uint64_t hash = 14695981039346656037ull;
	for (const char c : bytes)
	{
		hash ^= static_cast<std::uint8_t>(c);
		hash *= 1099511628211ull;
	}
	return hash;
}

std::string readText(std::string_view path)
{
	std::ifstream in{std::string(path), std::ios::binary};
	if (!in)
		throw Error("road fixups: cannot read " + std::string(path));
	std::ostringstream text;
	text << in.rdbuf();
	return text.str();
}

bool opFromName(std::string_view name, FixupOp& op)
{
	for (const FixupOp candidate : {FixupOp::MergeNode, FixupOp::SplitAt, FixupOp::ShareRun, FixupOp::ReconnectEnd, FixupOp::Move, FixupOp::Insert, FixupOp::Delete, FixupOp::Mark, FixupOp::Veto})
		if (name == fixupOpName(candidate))
		{
			op = candidate;
			return true;
		}
	return false;
}

int endFromName(std::string_view cell, int lineNo)
{
	if (cell == "start") return 0;
	if (cell == "end") return 1;
	fail(lineNo, "end must be start or end, got '" + std::string(cell) + "'");
}

RoadFixup parseRow(std::string_view line, int lineNo, int version)
{
	const std::vector<std::string_view> c = split(line);
	if (c.size() < 4)
		fail(lineNo, "expected at least road, op, index and status columns, got " + std::to_string(c.size()));
	RoadFixup row;
	row.line = lineNo;
	row.road = std::string(c[0]);
	if (row.road.empty())
		fail(lineNo, "empty road id");
	if (!opFromName(c[1], row.op))
		fail(lineNo, "unknown op '" + std::string(c[1]) + "'");
	if (isV2Op(row.op) && version < 2)
		fail(lineNo, "op '" + std::string(c[1]) + "' needs format version 2");
	const std::size_t cols = opColumns(row.op);
	if (c.size() != 3 + cols + 1 && c.size() != 3 + cols + 2)
		fail(lineNo, std::string(fixupOpName(row.op)) + " row: expected " + std::to_string(3 + cols + 1) + " or " + std::to_string(3 + cols + 2) + " columns, got " + std::to_string(c.size()));
	if (!c[2].empty())
	{
		row.index = whole(c[2], lineNo, "index");
		if (row.index < 0)
			fail(lineNo, "negative index");
	}
	const std::string_view* x = &c[3];
	switch (row.op)
	{
	case FixupOp::MergeNode:
		row.roadB = std::string(x[0]);
		row.indexB = whole(x[1], lineNo, "index_b");
		row.x = number(x[2], lineNo, "x");
		row.z = number(x[3], lineNo, "z");
		if (row.roadB.empty() || row.index < 0 || row.indexB < 0)
			fail(lineNo, "merge_node needs road_b, index and index_b");
		break;
	case FixupOp::SplitAt:
		if (row.index < 0)
			fail(lineNo, "split_at needs an index (the marker, or the segment a point lies on)");
		row.hasPos = !x[0].empty() || !x[1].empty() || !x[2].empty();
		if (row.hasPos)
		{
			row.x = number(x[0], lineNo, "x");
			row.y = number(x[1], lineNo, "y");
			row.z = number(x[2], lineNo, "z");
		}
		if (!x[3].empty())
		{
			row.hasJunction = true;
			row.junction = whole(x[3], lineNo, "junction");
		}
		break;
	case FixupOp::ShareRun:
		row.indexEnd = whole(x[0], lineNo, "index_end");
		row.roadB = std::string(x[1]);
		row.indexB = whole(x[2], lineNo, "index_b");
		row.indexBEnd = whole(x[3], lineNo, "index_b_end");
		if (x[4] != "0" && x[4] != "1")
			fail(lineNo, "rev must be 0 or 1");
		row.reversed = x[4] == "1";
		if (!x[5].empty())
		{
			row.hasJunction = true;
			row.junction = whole(x[5], lineNo, "junction");
		}
		if (!x[6].empty())
		{
			row.hasJunctionEnd = true;
			row.junctionEnd = whole(x[6], lineNo, "junction_end");
		}
		if (row.roadB.empty() || row.index < 0 || row.indexEnd <= row.index || row.indexB < 0 || row.indexBEnd < 0)
			fail(lineNo, "share_run needs index < index_end and road_b with both its markers");
		break;
	case FixupOp::ReconnectEnd:
		row.end = endFromName(x[0], lineNo);
		row.junction = whole(x[1], lineNo, "junction");
		row.hasJunction = true;
		if (row.index >= 0)
			fail(lineNo, "reconnect_end has no index");
		break;
	case FixupOp::Veto:
		if (!opFromName(x[0], row.vetoed) || row.vetoed == FixupOp::Veto || row.vetoed == FixupOp::Mark)
			fail(lineNo, "veto names an op it cannot cancel: '" + std::string(x[0]) + "'");
		row.roadB = std::string(x[1]);
		if (!x[2].empty())
			row.indexB = whole(x[2], lineNo, "index_b");
		if (!x[3].empty())
			row.end = endFromName(x[3], lineNo);
		if (row.vetoed == FixupOp::ReconnectEnd ? row.end < 0 : row.index < 0)
			fail(lineNo, "veto needs the vetoed row's index (reconnect_end: its end)");
		break;
	default:
		if (row.index < 0 && row.op != FixupOp::Mark)
			fail(lineNo, "empty index on a " + std::string(fixupOpName(row.op)) + " row");
		if (row.op == FixupOp::Move || row.op == FixupOp::Insert)
		{
			row.x = number(x[0], lineNo, "x");
			row.y = number(x[1], lineNo, "y");
			row.z = number(x[2], lineNo, "z");
			row.hasPos = true;
		}
		if (!x[3].empty() || !x[4].empty())
		{
			row.hasOld = true;
			row.oldX = number(x[3], lineNo, "old_x");
			row.oldZ = number(x[4], lineNo, "old_z");
		}
		if ((row.op == FixupOp::Move || row.op == FixupOp::Delete) && !row.hasOld)
			fail(lineNo, "a " + std::string(fixupOpName(row.op)) + " row needs old_x and old_z");
		break;
	}
	row.status = std::string(c[3 + cols]);
	if (row.status != "ok" && row.status != "unsure" && row.status != "bad")
		fail(lineNo, "unknown status '" + row.status + "'");
	if (c.size() > 3 + cols + 1)
		row.note = std::string(c[3 + cols + 1]);
	return row;
}

} // namespace

const char* fixupOpName(FixupOp op)
{
	switch (op)
	{
	case FixupOp::MergeNode: return "merge_node";
	case FixupOp::SplitAt: return "split_at";
	case FixupOp::ShareRun: return "share_run";
	case FixupOp::ReconnectEnd: return "reconnect_end";
	case FixupOp::Move: return "move";
	case FixupOp::Insert: return "insert";
	case FixupOp::Delete: return "delete";
	case FixupOp::Veto: return "veto";
	default: return "mark";
	}
}

std::int32_t derivedJunction(double x, double z)
{
	char buf[64];
	const auto clean = [](double v) { return std::fabs(v) < 0.005 ? 0.0 : v; }; // no "-0.00"
	std::snprintf(buf, sizeof buf, "junction %.2f,%.2f", clean(x), clean(z));
	const std::uint64_t h = fnv(buf);
	return static_cast<std::int32_t>(0x40000000u | static_cast<std::uint32_t>((h ^ (h >> 32)) & 0x3fffffffu));
}

RoadFixupTable parseRoadFixups(std::string_view text)
{
	RoadFixupTable table;
	bool versioned = false, headed = false;
	int lineNo = 0;
	for (std::size_t from = 0; from < text.size();)
	{
		const std::size_t nl = text.find('\n', from);
		std::string_view line = text.substr(from, nl == std::string_view::npos ? nl : nl - from);
		from = nl == std::string_view::npos ? text.size() : nl + 1;
		++lineNo;
		if (!line.empty() && line.back() == '\r')
			line.remove_suffix(1);
		if (line.empty())
			continue;
		if (line[0] == '#')
		{
			constexpr std::string_view tag = "# kenshi-road-fixups ";
			if (!versioned && line.substr(0, tag.size()) == tag)
			{
				table.version = whole(line.substr(tag.size()), lineNo, "version");
				if (table.version < 1 || table.version > kVersion)
					fail(lineNo, "format version " + std::to_string(table.version) + " is not supported (this build reads 1 to " + std::to_string(kVersion) + ")");
				versioned = true;
			}
			else if (versioned && !headed)
			{
				// The generated file's header lines, then free comments.
				const auto word = [&](std::string_view key) -> std::string_view
				{
					const std::string head = "# " + std::string(key) + " ";
					return line.substr(0, head.size()) == head ? line.substr(head.size()) : std::string_view();
				};
				if (const auto v = word("data-stamp"); !v.empty())
					table.dataStamp = std::string(v);
				else if (const auto v = word("tool"); !v.empty())
					table.tool = std::string(v);
				else if (const auto v = word("layer"); !v.empty())
				{
					const std::size_t sp = v.rfind(' ');
					if (sp == std::string_view::npos)
						table.errors.push_back("road fixups: line " + std::to_string(lineNo) + ": bad layer line");
					else
						table.layers.emplace_back(std::string(v.substr(0, sp)), static_cast<std::uint64_t>(std::strtoull(std::string(v.substr(sp + 1)).c_str(), nullptr, 10)));
				}
				else
					table.comments.push_back(std::string(line.size() > 2 ? line.substr(2) : std::string_view()));
			}
			continue;
		}
		if (!versioned)
			fail(lineNo, "the first line must be '# kenshi-road-fixups " + std::to_string(kVersion) + "'");
		if (!headed)
		{
			headed = true;
			if (line.substr(0, 5) != "road\t")
				fail(lineNo, "expected the header row");
			continue;
		}
		try { table.rows.push_back(parseRow(line, lineNo, table.version)); }
		catch (const Error& e) { table.errors.push_back(e.what()); }
	}
	if (!versioned)
		throw Error("road fixups: no '# kenshi-road-fixups " + std::to_string(kVersion) + "' line");
	return table;
}

namespace {

using Marker = RoadNetwork::Marker;

// One marker of a road being rebuilt: an original one (pos = its index) or a point a row inserted (pos = the segment + 0.5).
struct Pm
{
	Marker m;
	std::uint32_t origin = 0;
	double pos = 0.0;
	bool cut = false;
	bool hasJunction = false;
	std::int32_t junction = 0;
};

struct Ins
{
	Marker m;
	std::uint32_t origin = 0;
	bool cut = false, hasJunction = false;
	std::int32_t junction = 0;
	double t = 0.0; // along the segment (split_at points sort by it)
	bool point = false;
};

struct Edit
{
	bool moved = false, removed = false;
	Marker to;
	std::uint32_t moveOrigin = 0;
	bool cut = false, hasJunction = false;
	std::int32_t junction = 0;
	std::uint32_t cutOrigin = 0;
	std::vector<Ins> after;
};

struct Drop
{
	int lo, hi;
};

struct RoadEdits
{
	std::vector<Edit> edits;
	std::vector<Drop> drops;
	bool hasStart = false, hasEnd = false;
	std::int32_t newStart = 0, newEnd = 0;
	std::uint32_t reconnectOrigin = 0;
};

std::uint32_t tagOf(std::uint32_t file, int line) { return file | static_cast<std::uint32_t>(line & 0xffffff); }

} // namespace

namespace {

std::string pieceName(const std::string& sid, const Pm& entry, const std::vector<Marker>& base)
{
	if (entry.pos == std::floor(entry.pos))
		return sid + "/" + std::to_string(static_cast<int>(entry.pos));
	const int s = static_cast<int>(std::floor(entry.pos));
	const Marker& p = base[s];
	const Marker& q = base[s + 1];
	const double sx = q.x - p.x, sz = q.z - p.z, len2 = sx * sx + sz * sz;
	const double t = len2 > 0.0 ? std::clamp(((entry.m.x - p.x) * sx + (entry.m.z - p.z) * sz) / len2, 0.0, 1.0) : 0.0;
	return sid + "/" + std::to_string(s) + "+" + std::to_string(static_cast<int>(std::lround(t * 1000.0)));
}

std::vector<RoadFixupResult> applyImpl(std::vector<RoadNetwork::Road>& roads, const std::vector<RoadFixup>& rows, std::uint32_t file, const std::vector<std::string>& preSkip)
{
	std::vector<RoadFixupResult> results(rows.size());
	std::map<std::string, std::size_t> byId;
	for (std::size_t r = 0; r < roads.size(); ++r)
		byId[roads[r].sid] = r;
	// Rows of one road are judged on the list as the file finds it, so they are independent of each other and of file order.
	std::map<std::size_t, RoadEdits> state;
	const auto editsOf = [&](std::size_t r) -> RoadEdits&
	{
		const auto [slot, fresh] = state.try_emplace(r);
		if (fresh)
			slot->second.edits.resize(roads[r].markers.size());
		return slot->second;
	};
	const auto setCut = [](Edit& edit, bool has, std::int32_t junction, std::uint32_t origin)
	{
		edit.cut = true;
		if (has && !edit.hasJunction)
		{
			edit.hasJunction = true;
			edit.junction = junction;
		}
		if (edit.cutOrigin == 0)
			edit.cutOrigin = origin;
	};
	for (std::size_t i = 0; i < rows.size(); ++i)
	{
		const RoadFixup& row = rows[i];
		RoadFixupResult& result = results[i];
		if (i < preSkip.size() && !preSkip[i].empty())
		{
			result.why = preSkip[i];
			continue;
		}
		if (row.op == FixupOp::Veto)
		{
			result.why = "a veto row needs a generated table to cancel";
			continue;
		}
		const std::uint32_t tag = tagOf(file, row.line);
		const auto found = byId.find(row.road);
		if (found == byId.end())
		{
			result.why = "no such road";
			continue;
		}
		const std::size_t r = found->second;
		const RoadNetwork::Road& road = roads[r];
		const std::vector<Marker>& base = road.markers;
		const int count = static_cast<int>(base.size());
		const auto guard = [&](const std::vector<Marker>& list, int index) { return !row.hasOld || (std::fabs(list[index].x - row.oldX) <= kGuard && std::fabs(list[index].z - row.oldZ) <= kGuard); };
		if (row.op == FixupOp::ReconnectEnd)
		{
			RoadEdits& st = editsOf(r);
			(row.end == 0 ? st.hasStart : st.hasEnd) = true;
			(row.end == 0 ? st.newStart : st.newEnd) = row.junction;
			st.reconnectOrigin = tag;
			result.applied = true;
			continue;
		}
		if (row.op == FixupOp::Mark && row.index < 0)
		{
			result.applied = true;
			continue;
		}
		if (row.index >= count)
		{
			result.why = "index " + std::to_string(row.index) + " out of range (road has " + std::to_string(count) + " markers)";
			continue;
		}
		if (row.op == FixupOp::MergeNode)
		{
			const auto other = byId.find(row.roadB);
			if (other == byId.end())
			{
				result.why = "no such road_b '" + row.roadB + "'";
				continue;
			}
			const std::size_t rb = other->second;
			const std::vector<Marker>& baseB = roads[rb].markers;
			if (row.indexB >= static_cast<int>(baseB.size()))
			{
				result.why = "index_b " + std::to_string(row.indexB) + " out of range (road_b has " + std::to_string(baseB.size()) + " markers)";
				continue;
			}
			if (std::hypot(base[row.index].x - row.x, base[row.index].z - row.z) > kGuard)
			{
				result.why = "guard mismatch: marker is at (" + std::to_string(base[row.index].x) + ", " + std::to_string(base[row.index].z) + ")";
				continue;
			}
			const Marker& old = baseB[row.indexB];
			if (std::hypot(old.x - row.x, old.z - row.z) > kPairGuard)
			{
				result.why = "guard mismatch: road_b marker is at (" + std::to_string(old.x) + ", " + std::to_string(old.z) + "), over " + std::to_string(kPairGuard) + " u away";
				continue;
			}
			Edit& edit = editsOf(rb).edits[row.indexB];
			if (edit.moved || edit.removed)
			{
				result.why = "marker already edited by another row";
				continue;
			}
			edit.moved = true;
			edit.to = {row.x, old.y, row.z, roads[rb].width};
			edit.moveOrigin = tag;
			result.before = old;
			result.after = edit.to;
			result.applied = true;
			continue;
		}
		if (row.op == FixupOp::ShareRun)
		{
			const auto other = byId.find(row.roadB);
			if (other == byId.end() || other->second == r)
			{
				result.why = other == byId.end() ? "no such road_b '" + row.roadB + "'" : "road_b is the road itself";
				continue;
			}
			const std::vector<Marker>& baseB = roads[other->second].markers;
			const int countB = static_cast<int>(baseB.size());
			if (row.indexEnd >= count || row.indexB >= countB || row.indexBEnd >= countB)
			{
				result.why = "run end out of range";
				continue;
			}
			// A run end may be a point on one of road_b's segments (a T), so the guard is the distance to road_b's polyline.
			const auto offRoadB = [&](const Marker& a) // not `far`: a windows.h macro (kutil/executable.hpp pulls it in on Windows, kenshi-k16.15.104)
			{
				double best = 1.0e30;
				for (int k = 0; k + 1 < countB; ++k)
				{
					const double sx = baseB[k + 1].x - baseB[k].x, sz = baseB[k + 1].z - baseB[k].z, len2 = sx * sx + sz * sz;
					const double t = len2 > 0.0 ? std::clamp(((a.x - baseB[k].x) * sx + (a.z - baseB[k].z) * sz) / len2, 0.0, 1.0) : 0.0;
					best = std::min(best, std::hypot(baseB[k].x + sx * t - a.x, baseB[k].z + sz * t - a.z));
				}
				return best > kPairGuard;
			};
			if (offRoadB(base[row.index]) || offRoadB(base[row.indexEnd]))
			{
				result.why = "guard mismatch: the run ends do not lie on road_b";
				continue;
			}
			RoadEdits& st = editsOf(r);
			setCut(st.edits[row.index], row.hasJunction, row.junction, tag);
			setCut(st.edits[row.indexEnd], row.hasJunctionEnd, row.junctionEnd, tag);
			st.drops.push_back({row.index, row.indexEnd});
			result.applied = true;
			continue;
		}
		if (row.op == FixupOp::SplitAt)
		{
			RoadEdits& st = editsOf(r);
			if (row.hasPos)
			{
				if (row.index + 1 >= count)
				{
					result.why = "split_at a point after the last marker";
					continue;
				}
				Ins point{{row.x, row.y, row.z, road.width}, tag, true, row.hasJunction, row.junction, 0.0, true};
				const Marker& p = base[row.index];
				const Marker& q = base[row.index + 1];
				const double sx = q.x - p.x, sz = q.z - p.z, len2 = sx * sx + sz * sz;
				point.t = len2 > 0.0 ? ((row.x - p.x) * sx + (row.z - p.z) * sz) / len2 : 0.0;
				st.edits[row.index].after.push_back(point);
				result.after = point.m;
			} else {
				result.before = base[row.index];
				if (row.index > 0 && row.index + 1 < count)
					setCut(st.edits[row.index], row.hasJunction, row.junction, tag);
				// A road's end marker is already a junction: nothing to split.
			}
			result.applied = true;
			continue;
		}
		if (!guard(base, row.index))
		{
			result.why = "guard mismatch: marker is at (" + std::to_string(base[row.index].x) + ", " + std::to_string(base[row.index].z) + ")";
			continue;
		}
		Edit& edit = editsOf(r).edits[row.index];
		result.before = base[row.index];
		if (row.op == FixupOp::Mark)
		{
			result.applied = true;
			continue;
		}
		if (row.op == FixupOp::Insert)
		{
			if (row.index + 1 >= count)
			{
				result.why = "insert after the last marker";
				continue;
			}
			edit.after.push_back({{row.x, row.y, row.z, road.width}, tag, false, false, 0, 0.0, false});
			result.after = edit.after.back().m;
			result.applied = true;
			continue;
		}
		if (edit.moved || edit.removed)
		{
			result.why = "marker already edited by another row";
			continue;
		}
		if (row.op == FixupOp::Delete)
		{
			if (row.index == 0 || row.index + 1 == count)
			{
				result.why = "a road's end marker cannot be deleted";
				continue;
			}
			edit.removed = true;
		} else {
			edit.moved = true;
			edit.to = {row.x, row.y, row.z, road.width};
			edit.moveOrigin = tag;
			result.after = edit.to;
		}
		result.applied = true;
	}

	// Build the new roads; the length results of a road's rows are the road's before / after, and pieces counts the roads it became.
	struct Built
	{
		std::vector<RoadNetwork::Road> roads;
		double before = 0.0, after = 0.0;
	};
	std::map<std::size_t, Built> built;
	for (auto& [r, st] : state)
	{
		const RoadNetwork::Road& road = roads[r];
		const std::vector<Marker>& base = road.markers;
		const std::size_t n = base.size();
		Built& out = built[r];
		out.before = road.length;
		std::vector<Pm> pm;
		bool geometry = false;
		for (std::size_t m = 0; m < n; ++m)
		{
			Edit& e = st.edits[m];
			geometry = geometry || e.moved || e.removed || !e.after.empty() || e.cut;
			if (!e.removed)
			{
				Pm p;
				p.m = e.moved ? e.to : base[m];
				p.origin = e.moved ? e.moveOrigin : (road.origin.size() == n ? road.origin[m] : 0u);
				p.pos = static_cast<double>(m);
				p.cut = e.cut;
				p.hasJunction = e.hasJunction;
				p.junction = e.junction;
				pm.push_back(p);
			}
			std::stable_sort(e.after.begin(), e.after.end(), [](const Ins& a, const Ins& b) { return a.point != b.point ? !a.point : (a.point && a.t < b.t); });
			for (const Ins& ins : e.after)
				pm.push_back({ins.m, ins.origin, static_cast<double>(m) + 0.5, ins.cut, ins.hasJunction, ins.junction});
		}
		geometry = geometry || !st.drops.empty();
		const double total = polyline(base);
		std::vector<std::size_t> bound{0};
		for (std::size_t k = 1; k + 1 < pm.size(); ++k)
			if (pm[k].cut)
				bound.push_back(k);
		bound.push_back(pm.size() - 1);
		const bool whole = bound.size() == 2;
		for (std::size_t p = 0; p + 1 < bound.size(); ++p)
		{
			const std::size_t a = bound[p], z = bound[p + 1];
			bool dropped = false;
			for (const Drop& d : st.drops)
				dropped = dropped || (pm[a].pos >= d.lo && pm[z].pos <= d.hi);
			if (dropped)
				continue;
			RoadNetwork::Road piece = road;
			piece.markers.clear();
			piece.origin.clear();
			bool tagged = false;
			for (std::size_t k = a; k <= z; ++k)
			{
				piece.markers.push_back(pm[k].m);
				piece.origin.push_back(pm[k].origin);
				tagged = tagged || pm[k].origin != 0;
			}
			if (!tagged)
				piece.origin.clear();
			piece.start = a == 0 ? (st.hasStart ? st.newStart : road.start) : (pm[a].hasJunction ? pm[a].junction : derivedJunction(pm[a].m.x, pm[a].m.z));
			piece.end = z + 1 == pm.size() ? (st.hasEnd ? st.newEnd : road.end) : (pm[z].hasJunction ? pm[z].junction : derivedJunction(pm[z].m.x, pm[z].m.z));
			const double len = polyline(piece.markers);
			if (whole)
			{
				const double before = total;
				piece.length = geometry ? (before > 0.0 ? road.length * len / before : len) : road.length;
				if (geometry && piece.original.empty())
					piece.original = base;
			} else {
				piece.length = std::max(0.01, total > 0.0 ? road.length * len / total : len);
				piece.id = piece.sid = pieceName(road.sid, pm[a], base);
				piece.original.clear();
			}
			piece.patched = piece.patched || geometry;
			out.after += piece.length;
			out.roads.push_back(std::move(piece));
		}
	}
	std::vector<RoadNetwork::Road> next;
	for (std::size_t r = 0; r < roads.size(); ++r)
	{
		const auto found = built.find(r);
		if (found == built.end())
			next.push_back(std::move(roads[r]));
		else
			for (RoadNetwork::Road& piece : found->second.roads)
				next.push_back(std::move(piece));
	}
	roads = std::move(next);
	for (std::size_t i = 0; i < rows.size(); ++i)
	{
		const auto road = byId.find(rows[i].road);
		const auto b = road == byId.end() ? built.end() : built.find(road->second);
		if (!results[i].applied)
			continue;
		if (b != built.end() && rows[i].op != FixupOp::Mark)
		{
			results[i].lengthBefore = b->second.before;
			results[i].lengthAfter = b->second.after;
			results[i].pieces = b->second.roads.size() > 1 || (b->second.roads.size() == 1 && b->second.roads[0].sid != rows[i].road) ? static_cast<int>(b->second.roads.size()) : 0;
		}
	}
	return results;
}

} // namespace

std::vector<RoadFixupResult> applyRoadFixups(std::vector<RoadNetwork::Road>& roads, const std::vector<RoadFixup>& rows)
{
	return applyImpl(roads, rows, kOriginHand, {});
}

RoadFixupApplied applyRoadFixupTables(std::vector<RoadNetwork::Road>& roads, const RoadFixupTable* generated, const RoadFixupTable* hand)
{
	RoadFixupApplied out;
	const std::vector<RoadFixup> none;
	const std::vector<RoadFixup>& genRows = generated != nullptr ? generated->rows : none;
	const std::vector<RoadFixup>& handRows = hand != nullptr ? hand->rows : none;
	// A hand veto cancels the generated row with the same key (op, road, index[, road_b, index_b][, end]).
	std::vector<std::string> genSkip(genRows.size()), handSkip(handRows.size());
	std::vector<bool> vetoUsed(handRows.size(), false);
	for (std::size_t v = 0; v < handRows.size(); ++v)
	{
		const RoadFixup& veto = handRows[v];
		if (veto.op != FixupOp::Veto)
			continue;
		for (std::size_t g = 0; g < genRows.size(); ++g)
		{
			const RoadFixup& row = genRows[g];
			if (row.op == veto.vetoed && row.road == veto.road && row.index == veto.index && row.roadB == veto.roadB && row.indexB == veto.indexB && (row.op != FixupOp::ReconnectEnd || row.end == veto.end))
			{
				genSkip[g] = "vetoed by hand row " + std::to_string(veto.line);
				vetoUsed[v] = true;
			}
		}
	}
	out.generated = applyImpl(roads, genRows, kOriginGenerated, genSkip);
	for (std::size_t v = 0; v < handRows.size(); ++v)
		if (handRows[v].op == FixupOp::Veto && !vetoUsed[v])
			handSkip[v] = std::string("veto names no generated row (") + fixupOpName(handRows[v].vetoed) + " " + handRows[v].road + " #" + std::to_string(handRows[v].index) + ")";
	// Vetoes that matched are done; they must not reach the applier's "needs a generated table" refusal.
	std::vector<RoadFixup> handApply = handRows;
	for (std::size_t v = 0; v < handApply.size(); ++v)
		if (handApply[v].op == FixupOp::Veto && vetoUsed[v])
			handApply[v].op = FixupOp::Mark, handApply[v].index = -1;
	out.hand = applyImpl(roads, handApply, kOriginHand, handSkip);
	return out;
}

std::string writeRoadFixups(const RoadFixupTable& table)
{
	std::vector<const RoadFixup*> rows;
	bool v2 = table.version >= 2 || !table.dataStamp.empty();
	for (const RoadFixup& row : table.rows)
	{
		rows.push_back(&row);
		v2 = v2 || isV2Op(row.op);
	}
	// merge_node, split_at, share_run, reconnect_end, then the v1 ops together, then veto; each group by road, then index.
	const auto group = [](FixupOp op)
	{
		switch (op)
		{
		case FixupOp::MergeNode: return 0;
		case FixupOp::SplitAt: return 1;
		case FixupOp::ShareRun: return 2;
		case FixupOp::ReconnectEnd: return 3;
		case FixupOp::Veto: return 5;
		default: return 4;
		}
	};
	std::stable_sort(rows.begin(), rows.end(), [&](const RoadFixup* a, const RoadFixup* b)
	{
		if (group(a->op) != group(b->op))
			return group(a->op) < group(b->op);
		if (a->road != b->road)
			return a->road < b->road;
		if (a->index != b->index)
			return a->index < b->index;
		return a->indexB < b->indexB;
	});
	std::string out = "# kenshi-road-fixups " + std::to_string(v2 ? 2 : 1) + "\n";
	if (!table.dataStamp.empty())
		out += "# data-stamp " + table.dataStamp + "\n";
	if (!table.tool.empty())
		out += "# tool " + table.tool + "\n";
	const auto clean = [](std::string text)
	{
		for (char& c : text)
			if (c == '\t' || c == '\n' || c == '\r')
				c = ' ';
		return text;
	};
	for (const auto& [name, size] : table.layers)
		out += "# layer " + clean(name) + " " + std::to_string(size) + "\n";
	for (const std::string& comment : table.comments)
		out += "# " + clean(comment) + "\n";
	out += std::string(v2 ? kHeaderV2 : kHeaderV1) + "\n";
	char buf[64];
	const auto num = [&](double v)
	{
		std::snprintf(buf, sizeof buf, "%.2f", v);
		return std::string(buf);
	};
	const auto opt = [](bool has, std::int32_t v) { return has ? std::to_string(v) : std::string(); };
	for (const RoadFixup* row : rows)
	{
		std::string line = clean(row->road) + '\t' + fixupOpName(row->op) + '\t' + (row->index >= 0 ? std::to_string(row->index) : std::string());
		const auto cell = [&](const std::string& text) { line += '\t' + text; };
		switch (row->op)
		{
		case FixupOp::MergeNode:
			cell(clean(row->roadB)); cell(std::to_string(row->indexB)); cell(num(row->x)); cell(num(row->z));
			break;
		case FixupOp::SplitAt:
			cell(row->hasPos ? num(row->x) : ""); cell(row->hasPos ? num(row->y) : ""); cell(row->hasPos ? num(row->z) : ""); cell(opt(row->hasJunction, row->junction));
			break;
		case FixupOp::ShareRun:
			cell(std::to_string(row->indexEnd)); cell(clean(row->roadB)); cell(std::to_string(row->indexB)); cell(std::to_string(row->indexBEnd)); cell(row->reversed ? "1" : "0");
			cell(opt(row->hasJunction, row->junction)); cell(opt(row->hasJunctionEnd, row->junctionEnd));
			break;
		case FixupOp::ReconnectEnd:
			cell(row->end == 0 ? "start" : "end"); cell(std::to_string(row->junction));
			break;
		case FixupOp::Veto:
			cell(fixupOpName(row->vetoed)); cell(clean(row->roadB)); cell(row->indexB >= 0 ? std::to_string(row->indexB) : ""); cell(row->end < 0 ? "" : row->end == 0 ? "start" : "end");
			break;
		default:
		{
			const bool pos = row->op == FixupOp::Move || row->op == FixupOp::Insert;
			cell(pos ? num(row->x) : ""); cell(pos ? num(row->y) : ""); cell(pos ? num(row->z) : "");
			cell(row->hasOld ? num(row->oldX) : ""); cell(row->hasOld ? num(row->oldZ) : "");
		}
		}
		cell(row->status);
		cell(clean(row->note));
		out += line + '\n';
	}
	return out;
}

std::uint64_t roadFixupsHash(std::string_view path)
{
	std::error_code error;
	if (path.empty() || !std::filesystem::is_regular_file(std::string(path), error))
		return 0;
	const std::string text = readText(path);
	try { return parseRoadFixups(text).rows.empty() ? 0 : fnv(text); }
	catch (const Error&) { return 0; } // a bad table loads unpatched
}

std::uint64_t foldRoadFixups(std::uint64_t dataHash, std::string_view path)
{
	const std::uint64_t table = roadFixupsHash(path);
	return table == 0 ? dataHash : (dataHash ^ table) * 1099511628211ull;
}

std::string fixupFilePath(const char* envName, const char* file, const char* sourceDefault)
{
	if (const char* env = std::getenv(envName))
		return env;
	std::error_code error;
	const std::filesystem::path exe = kutil::executablePath(error);
	if (!error)
	{
		const std::string beside = (exe.parent_path() / "simdata" / "fixups" / file).string();
		if (std::filesystem::is_regular_file(beside, error))
			return beside;
	}
	if (sourceDefault != nullptr && std::filesystem::is_regular_file(sourceDefault, error))
		return sourceDefault;
	return {};
}

std::string defaultRoadNormalizedPath()
{
#ifdef KSIM_ROAD_NORMALIZED_DEFAULT
	return fixupFilePath("KSIM_ROAD_NORMALIZED", "roads_normalized.tsv", KSIM_ROAD_NORMALIZED_DEFAULT);
#else
	return fixupFilePath("KSIM_ROAD_NORMALIZED", "roads_normalized.tsv", nullptr);
#endif
}

std::string defaultRoadFixupsPath()
{
#ifdef KSIM_ROAD_FIXUPS_DEFAULT
	return fixupFilePath("KSIM_ROAD_FIXUPS", "roads.tsv", KSIM_ROAD_FIXUPS_DEFAULT);
#else
	return fixupFilePath("KSIM_ROAD_FIXUPS", "roads.tsv", nullptr);
#endif
}

} // namespace kworld

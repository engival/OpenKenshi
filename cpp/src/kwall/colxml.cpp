// The PhysX 2.8 NXUSTREAM2 collision .xml reader, CPU only: the parse half of stormview/src/collision.cpp (itself an adapted copy of the
// kenshi client's kworld/collision.cpp; format: kenshi docs/formats/COLLISION_FORMAT.md), without stormview's parts list and GPU upload.
#include "colxml.hpp"

#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string_view>

namespace kwall
{

namespace
{

constexpr double kPi = 3.14159265358979323846;

// NxMat34: 9 rotation values row-major, then translation; p' = M p + t.
struct Pose
{
	std::array<double, 12> v{ 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0 };

	std::array<double, 3> apply(const std::array<double, 3>& p) const
	{
		return { v[0] * p[0] + v[1] * p[1] + v[2] * p[2] + v[9], v[3] * p[0] + v[4] * p[1] + v[5] * p[2] + v[10], v[6] * p[0] + v[7] * p[1] + v[8] * p[2] + v[11] };
	}
};

// a * b: apply b first.
Pose compose(const Pose& a, const Pose& b)
{
	Pose out;
	for (int i = 0; i < 3; i++)
	{
		for (int j = 0; j < 3; j++)
		{
			double sum = 0.0;
			for (int k = 0; k < 3; k++) { sum += a.v[3 * i + k] * b.v[3 * k + j]; }
			out.v[3 * i + j] = sum;
		}
		out.v[9 + i] = a.v[3 * i] * b.v[9] + a.v[3 * i + 1] * b.v[10] + a.v[3 * i + 2] * b.v[11] + a.v[9 + i];
	}
	return out;
}

Pose parsePose(std::string_view text)
{
	Pose pose;
	std::istringstream in{ std::string(text) };
	for (double& value : pose.v)
	{
		if (!(in >> value)) { throw std::runtime_error("collision pose with fewer than 12 values"); }
	}
	return pose;
}

struct Soup
{
	std::vector<std::array<double, 3>> points;
	std::vector<uint32_t> indices;
};

template <class T>
T readLE(const std::string& bytes, size_t offset)
{
	if (offset + sizeof(T) > bytes.size()) { throw std::runtime_error("cooked collision stream is truncated"); }
	T value;
	memcpy(&value, bytes.data() + offset, sizeof(T));
	return value;
}

Soup readVertices(const std::string& bytes, size_t offset, uint32_t count)
{
	Soup soup;
	for (uint32_t i = 0; i < count; i++)
	{
		soup.points.push_back({ readLE<float>(bytes, offset + 12ull * i), readLE<float>(bytes, offset + 12ull * i + 4), readLE<float>(bytes, offset + 12ull * i + 8) });
	}
	return soup;
}

void checkIndices(const Soup& soup)
{
	for (const uint32_t index : soup.indices)
	{
		if (index >= soup.points.size()) { throw std::runtime_error("cooked collision index out of range"); }
	}
}

// 'NXS\x01MESH': header u32s at 8..35 (version, flags, 0.001, 255, 0, Nv, Nt), Nv*3 f32, then Nt*3 u8 indices (u16 when flags & 0x10).
Soup decodeTriangleMesh(const std::string& bytes)
{
	const uint32_t flags = readLE<uint32_t>(bytes, 12), vertexCount = readLE<uint32_t>(bytes, 28), triangleCount = readLE<uint32_t>(bytes, 32);
	Soup soup = readVertices(bytes, 36, vertexCount);
	const size_t offset = 36 + 12ull * vertexCount;
	const bool wide = (flags & 0x10) != 0;
	for (uint32_t i = 0; i < 3ull * triangleCount; i++) { soup.indices.push_back(wide ? readLE<uint16_t>(bytes, offset + 2ull * i) : readLE<uint8_t>(bytes, offset + i)); }
	checkIndices(soup);
	return soup;
}

// 'NXS\x01CVXM': the 'ICE\x01CVHL' chunk holds 7 u32 (5, Nv, Nt, ...), Nv*3 f32, one u32, then Nt*3 u8 indices.
Soup decodeConvexMesh(const std::string& bytes)
{
	const size_t tag = bytes.find("ICE\x01" "CVHL", 8);
	if (tag == std::string::npos) { throw std::runtime_error("convex mesh without a CVHL chunk"); }
	const uint32_t vertexCount = readLE<uint32_t>(bytes, tag + 12), triangleCount = readLE<uint32_t>(bytes, tag + 16);
	Soup soup = readVertices(bytes, tag + 36, vertexCount);
	const size_t offset = tag + 36 + 12ull * vertexCount + 4;
	for (uint32_t i = 0; i < 3ull * triangleCount; i++) { soup.indices.push_back(readLE<uint8_t>(bytes, offset + i)); }
	if (soup.indices.empty()) { throw std::runtime_error("convex mesh without triangles"); }
	checkIndices(soup);
	return soup;
}

Soup decodeCooked(const std::string& bytes)
{
	if (bytes.compare(0, 8, "NXS\x01" "MESH") == 0) { return decodeTriangleMesh(bytes); }
	if (bytes.compare(0, 8, "NXS\x01" "CVXM") == 0) { return decodeConvexMesh(bytes); }
	throw std::runtime_error("unknown cooked collision stream");
}

Soup boxSoup(double hx, double hy, double hz)
{
	Soup soup;
	soup.points = { { -hx, -hy, -hz }, { hx, -hy, -hz }, { hx, hy, -hz }, { -hx, hy, -hz }, { -hx, -hy, hz }, { hx, -hy, hz }, { hx, hy, hz }, { -hx, hy, hz } };
	soup.indices = { 0, 2, 1, 0, 3, 2, 4, 5, 6, 4, 6, 7, 0, 1, 5, 0, 5, 4, 1, 2, 6, 1, 6, 5, 2, 3, 7, 2, 7, 6, 3, 0, 4, 3, 4, 7 };
	return soup;
}

// Along local Y; `height` is the distance between the hemisphere centres (COLLISION_FORMAT.md 1.1: a hypothesis).
Soup capsuleSoup(double radius, double height)
{
	constexpr int kSegments = 12, kRings = 3;
	std::vector<std::pair<double, double>> rows;	// y, ring radius
	for (int i = kRings; i >= 0; i--) { rows.emplace_back(-height / 2 - radius * std::sin(kPi / 2 * i / kRings), radius * std::cos(kPi / 2 * i / kRings)); }
	for (int i = 0; i <= kRings; i++) { rows.emplace_back(height / 2 + radius * std::sin(kPi / 2 * i / kRings), radius * std::cos(kPi / 2 * i / kRings)); }
	Soup soup;
	for (const auto& [y, r] : rows)
	{
		for (int k = 0; k < kSegments; k++) { soup.points.push_back({ r * std::cos(2 * kPi * k / kSegments), y, r * std::sin(2 * kPi * k / kSegments) }); }
	}
	for (uint32_t ring = 0; ring + 1 < rows.size(); ring++)
	{
		for (uint32_t k = 0; k < (uint32_t)kSegments; k++)
		{
			const uint32_t a = ring * kSegments, b = a + kSegments, k2 = (k + 1) % kSegments;
			soup.indices.insert(soup.indices.end(), { a + k, b + k, b + k2, a + k, b + k2, a + k2 });
		}
	}
	return soup;
}

// ---- minimal XML scanner: the files are machine-written and regular

struct Tag
{
	std::string_view name, attrs;
	bool close = false, selfClose = false;
};

class Scanner
{
public:
	explicit Scanner(std::string_view text) : text_(text) {}

	bool next(Tag& tag)
	{
		for (;;)
		{
			const size_t open = text_.find('<', pos_);
			if (open == std::string_view::npos || open + 1 >= text_.size()) { return false; }
			const char lead = text_[open + 1];
			if (lead == '?' || lead == '!')
			{
				const size_t end = text_.find('>', open);
				if (end == std::string_view::npos) { return false; }
				pos_ = end + 1;
				continue;
			}
			size_t cursor = open + 1;
			tag = {};
			if (text_[cursor] == '/') { tag.close = true; cursor++; }
			const size_t nameStart = cursor;
			while (cursor < text_.size() && !std::isspace((unsigned char)text_[cursor]) && text_[cursor] != '>' && text_[cursor] != '/') { cursor++; }
			tag.name = text_.substr(nameStart, cursor - nameStart);
			const size_t attrStart = cursor;
			char quote = 0;
			while (cursor < text_.size() && (quote != 0 || text_[cursor] != '>'))
			{
				const char c = text_[cursor];
				if (quote != 0) { quote = c == quote ? 0 : quote; }
				else if (c == '"' || c == '\'') { quote = c; }
				cursor++;
			}
			if (cursor >= text_.size()) { return false; }
			tag.attrs = text_.substr(attrStart, cursor - attrStart);
			tag.selfClose = !tag.attrs.empty() && tag.attrs.back() == '/';
			pos_ = cursor + 1;
			return true;
		}
	}

	std::string_view textUntilClose(std::string_view name)
	{
		const std::string closing = "</" + std::string(name) + ">";
		const size_t end = text_.find(closing, pos_);
		if (end == std::string_view::npos) { throw std::runtime_error("unterminated <" + std::string(name) + ">"); }
		const std::string_view inner = text_.substr(pos_, end - pos_);
		pos_ = end + closing.size();
		return inner;
	}

private:
	std::string_view text_;
	size_t pos_ = 0;
};

std::string_view attribute(std::string_view attrs, std::string_view name)
{
	const std::string needle = std::string(name) + "=\"";
	for (size_t at = 0; (at = attrs.find(needle, at)) != std::string_view::npos; at += needle.size())
	{
		if (at == 0 || std::isspace((unsigned char)attrs[at - 1]))
		{
			const size_t start = at + needle.size();
			return attrs.substr(start, attrs.find('"', start) - start);
		}
	}
	return {};
}

std::array<double, 3> parseVec3(std::string_view text)
{
	std::array<double, 3> out{};
	std::istringstream in{ std::string(text) };
	for (double& value : out)
	{
		if (!(in >> value)) { throw std::runtime_error("collision vector with fewer than 3 values"); }
	}
	return out;
}

std::string decodeHex(std::string_view text)
{
	std::string bytes;
	bytes.reserve(text.size() / 2);
	int high = -1;
	for (const char c : text)
	{
		int nibble;
		if (c >= '0' && c <= '9') { nibble = c - '0'; }
		else if (c >= 'a' && c <= 'f') { nibble = c - 'a' + 10; }
		else if (c >= 'A' && c <= 'F') { nibble = c - 'A' + 10; }
		else { continue; }
		if (high < 0) { high = nibble; }
		else
		{
			bytes.push_back((char)(high * 16 + nibble));
			high = -1;
		}
	}
	return bytes;
}

struct RawShape
{
	std::string kind;		// box, convex, mesh, capsule, sphere, plane
	Pose localPose;
	std::string meshData;
	std::array<double, 3> box{};
	double radius = 0.0, height = 0.0;
};

struct RawActor
{
	std::string name;
	Pose globalPose;
	std::vector<RawShape> shapes;
};

const char* shapeKindOf(std::string_view name)
{
	if (name == "NxConvexShapeDesc") { return "convex"; }
	if (name == "NxTriangleMeshShapeDesc") { return "mesh"; }
	if (name == "NxBoxShapeDesc") { return "box"; }
	if (name == "NxCapsuleShapeDesc") { return "capsule"; }
	if (name == "NxSphereShapeDesc") { return "sphere"; }
	if (name == "NxPlaneShapeDesc") { return "plane"; }
	return nullptr;
}

}

bool colxml_load(const std::string& path, std::vector<ColShape>& shapes, int& planes, std::string& err)
{
	std::ifstream in(path, std::ios::binary);
	if (!in) { err = "cannot open " + path; return false; }
	std::stringstream ss;
	ss << in.rdbuf();
	const std::string text = ss.str();
	planes = 0;
	try
	{
		std::map<std::string, Soup> meshes;
		std::vector<RawActor> actors;
		std::vector<std::string_view> stack;
		std::string meshId;
		Scanner scanner(text);
		Tag tag;
		while (scanner.next(tag))
		{
			if (tag.close)
			{
				if (!stack.empty()) { stack.pop_back(); }
				continue;
			}
			const std::string_view parent = stack.empty() ? std::string_view() : stack.back();
			const char* kind = shapeKindOf(tag.name);
			if (tag.name == "NxConvexMeshDesc" || tag.name == "NxTriangleMeshDesc") { meshId = std::string(attribute(tag.attrs, "id")); }
			else if (tag.name == "cookedData" && !tag.selfClose)
			{
				const std::string_view hex = scanner.textUntilClose(tag.name);
				if (hex.find_first_not_of(" \t\r\n") != std::string_view::npos) { meshes[meshId] = decodeCooked(decodeHex(hex)); }
				continue;
			}
			else if (tag.name == "NxActorDesc")
			{
				actors.emplace_back();
				actors.back().name = std::string(attribute(tag.attrs, "name"));
			}
			else if (tag.name == "globalPose" && parent == "NxActorDesc" && !actors.empty())
			{
				actors.back().globalPose = parsePose(scanner.textUntilClose(tag.name));
				continue;
			}
			else if (parent == "NxActorDesc" && kind && !actors.empty())
			{
				RawShape s;
				s.kind = kind;
				if (s.kind == "box") { s.box = parseVec3(attribute(tag.attrs, "dimensions")); }
				else if (s.kind == "capsule" || s.kind == "sphere")
				{
					s.radius = std::stod(std::string(attribute(tag.attrs, "radius")));
					if (s.kind == "capsule") { s.height = std::stod(std::string(attribute(tag.attrs, "height"))); }
				}
				else if (s.kind == "convex" || s.kind == "mesh") { s.meshData = std::string(attribute(tag.attrs, "meshData")); }
				actors.back().shapes.push_back(s);
			}
			else if (tag.name == "localPose" && parent == "NxShapeDesc" && !actors.empty() && !actors.back().shapes.empty())
			{
				actors.back().shapes.back().localPose = parsePose(scanner.textUntilClose(tag.name));
				continue;
			}
			if (!tag.selfClose) { stack.push_back(tag.name); }
		}
		for (const RawActor& actor : actors)
		{
			for (const RawShape& s : actor.shapes)
			{
				Soup soup;
				if (s.kind == "plane") { planes++; continue; }
				if (s.kind == "box") { soup = boxSoup(s.box[0], s.box[1], s.box[2]); }
				else if (s.kind == "capsule") { soup = capsuleSoup(s.radius, s.height); }
				else if (s.kind == "sphere") { soup = capsuleSoup(s.radius, 0.0); }
				else
				{
					const auto found = meshes.find(s.meshData);
					if (found == meshes.end()) { throw std::runtime_error(actor.name + ": " + s.kind + " " + s.meshData + " not found in the file"); }
					soup = found->second;
				}
				const Pose pose = compose(actor.globalPose, s.localPose);
				ColShape out;
				out.name = (actor.name.empty() ? std::string("(unnamed actor)") : actor.name) + " " + s.kind;
				out.idx = soup.indices;
				for (const auto& point : soup.points)
				{
					const std::array<double, 3> p = pose.apply(point);
					// Collision files are z-up: the game folds (x, y, z) -> (x, z, -y).
					out.pos.insert(out.pos.end(), { (float)p[0], (float)p[2], (float)-p[1] });
				}
				shapes.push_back(std::move(out));
			}
		}
	}
	catch (const std::exception& e)
	{
		err = path + ": " + e.what();
		return false;
	}
	return true;
}

}	// namespace kwall

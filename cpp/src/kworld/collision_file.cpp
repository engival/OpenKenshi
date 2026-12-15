// NXUSTREAM2 XML collision files (collision_file.hpp; docs/formats/COLLISION_FORMAT.md). Original-data reader, part of korig.
#include "kworld/collision_file.hpp"
#include "kworld/error.hpp"

#include <cmath>
#include <cstring>
#include <map>
#include <sstream>
#include <string>
#include <utility>

namespace kworld {

namespace {

constexpr double kPi = 3.14159265358979323846;

// NxMat34: 9 rotation values row-major, then translation; p' = M p + t.
struct Pose
{
	std::array<double, 12> v{ 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0 };

	std::array<double, 3> apply(const std::array<double, 3>& p) const
	{
		return {
			v[0] * p[0] + v[1] * p[1] + v[2] * p[2] + v[9],
			v[3] * p[0] + v[4] * p[1] + v[5] * p[2] + v[10],
			v[6] * p[0] + v[7] * p[1] + v[8] * p[2] + v[11],
		};
	}
};

// a * b: apply b first.
Pose compose(const Pose& a, const Pose& b)
{
	Pose out;
	for (int i = 0; i < 3; ++i)
	{
		for (int j = 0; j < 3; ++j)
		{
			double sum = 0.0;
			for (int k = 0; k < 3; ++k)
				sum += a.v[3 * i + k] * b.v[3 * k + j];
			out.v[3 * i + j] = sum;
		}
		out.v[9 + i] = a.v[3 * i] * b.v[9] + a.v[3 * i + 1] * b.v[10]
			+ a.v[3 * i + 2] * b.v[11] + a.v[9 + i];
	}
	return out;
}

Pose parsePose(std::string_view text)
{
	Pose pose;
	std::istringstream in{ std::string(text) };
	for (double& value : pose.v)
		if (!(in >> value))
			throw Error("collision pose with fewer than 12 values");
	return pose;
}

// Triangle soup of one shape before the pose: positions and indices.
struct Soup
{
	std::vector<std::array<double, 3>> points;
	std::vector<std::uint32_t> indices;
};

template <class T>
T readLE(const std::string& bytes, std::size_t offset)
{
	if (offset + sizeof(T) > bytes.size())
		throw Error("cooked collision stream is truncated");
	T value;
	std::memcpy(&value, bytes.data() + offset, sizeof(T));
	return value;
}

Soup readVertices(const std::string& bytes, std::size_t offset, std::uint32_t count)
{
	Soup soup;
	soup.points.reserve(count);
	for (std::uint32_t i = 0; i < count; ++i)
		soup.points.push_back({ readLE<float>(bytes, offset + 12ull * i),
			readLE<float>(bytes, offset + 12ull * i + 4),
			readLE<float>(bytes, offset + 12ull * i + 8) });
	return soup;
}

void checkIndices(const Soup& soup)
{
	for (const std::uint32_t index : soup.indices)
		if (index >= soup.points.size())
			throw Error("cooked collision index out of range");
}

// 'NXS\x01MESH': header u32s at 8..35 (version, flags, 0.001, 255, 0, Nv,
// Nt), Nv*3 f32, then Nt*3 u8 indices (u16 when flags & 0x10).
Soup decodeTriangleMesh(const std::string& bytes)
{
	const auto flags = readLE<std::uint32_t>(bytes, 12);
	const auto vertexCount = readLE<std::uint32_t>(bytes, 28);
	const auto triangleCount = readLE<std::uint32_t>(bytes, 32);
	Soup soup = readVertices(bytes, 36, vertexCount);
	std::size_t offset = 36 + 12ull * vertexCount;
	const bool wide = (flags & 0x10) != 0;
	for (std::uint32_t i = 0; i < 3ull * triangleCount; ++i)
		soup.indices.push_back(wide ? readLE<std::uint16_t>(bytes, offset + 2ull * i)
			: readLE<std::uint8_t>(bytes, offset + i));
	checkIndices(soup);
	return soup;
}

// 'NXS\x01CVXM': the 'ICE\x01CVHL' chunk holds 7 u32 (5, Nv, Nt, ...),
// Nv*3 f32, one u32, then Nt*3 u8 indices.
Soup decodeConvexMesh(const std::string& bytes)
{
	const std::size_t tag = bytes.find("ICE\x01" "CVHL", 8);
	if (tag == std::string::npos)
		throw Error("convex mesh without a CVHL chunk");
	const auto vertexCount = readLE<std::uint32_t>(bytes, tag + 12);
	const auto triangleCount = readLE<std::uint32_t>(bytes, tag + 16);
	Soup soup = readVertices(bytes, tag + 36, vertexCount);
	const std::size_t offset = tag + 36 + 12ull * vertexCount + 4;
	for (std::uint32_t i = 0; i < 3ull * triangleCount; ++i)
		soup.indices.push_back(readLE<std::uint8_t>(bytes, offset + i));
	if (soup.indices.empty())
		throw Error("convex mesh without triangles");
	checkIndices(soup);
	return soup;
}

Soup decodeCooked(const std::string& bytes)
{
	if (bytes.compare(0, 8, "NXS\x01" "MESH") == 0)
		return decodeTriangleMesh(bytes);
	if (bytes.compare(0, 8, "NXS\x01" "CVXM") == 0)
		return decodeConvexMesh(bytes);
	throw Error("unknown cooked collision stream");
}

Soup boxSoup(double hx, double hy, double hz)
{
	Soup soup;
	soup.points = { { -hx, -hy, -hz }, { hx, -hy, -hz }, { hx, hy, -hz }, { -hx, hy, -hz },
		{ -hx, -hy, hz }, { hx, -hy, hz }, { hx, hy, hz }, { -hx, hy, hz } };
	soup.indices = { 0, 2, 1, 0, 3, 2, 4, 5, 6, 4, 6, 7, 0, 1, 5, 0, 5, 4,
		1, 2, 6, 1, 6, 5, 2, 3, 7, 2, 7, 6, 3, 0, 4, 3, 4, 7 };
	return soup;
}

// Along local Y; `height` is the distance between the hemisphere centres
// (COLLISION_FORMAT.md section 1.1: axis and origin are a hypothesis).
Soup capsuleSoup(double radius, double height)
{
	constexpr int kSegments = 12;
	constexpr int kRings = 3;
	std::vector<std::pair<double, double>> rows; // y, ring radius
	for (int i = kRings; i >= 0; --i)
	{
		const double angle = kPi / 2 * i / kRings;
		rows.emplace_back(-height / 2 - radius * std::sin(angle), radius * std::cos(angle));
	}
	for (int i = 0; i <= kRings; ++i)
	{
		const double angle = kPi / 2 * i / kRings;
		rows.emplace_back(height / 2 + radius * std::sin(angle), radius * std::cos(angle));
	}
	Soup soup;
	for (const auto& [y, ringRadius] : rows)
		for (int k = 0; k < kSegments; ++k)
			soup.points.push_back({ ringRadius * std::cos(2 * kPi * k / kSegments), y,
				ringRadius * std::sin(2 * kPi * k / kSegments) });
	for (std::size_t ring = 0; ring + 1 < rows.size(); ++ring)
	{
		for (int k = 0; k < kSegments; ++k)
		{
			const auto a = static_cast<std::uint32_t>(ring * kSegments);
			const auto b = a + kSegments;
			const auto k2 = static_cast<std::uint32_t>((k + 1) % kSegments);
			const auto k1 = static_cast<std::uint32_t>(k);
			// A pole ring has radius 0: its triangles collapse and are dropped.
			for (const std::array<std::uint32_t, 3>& tri :
				{ std::array<std::uint32_t, 3>{ a + k1, b + k1, b + k2 },
					std::array<std::uint32_t, 3>{ a + k1, b + k2, a + k2 } })
			{
				const auto same = [&](int i, int j) { return soup.points[tri[i]] == soup.points[tri[j]]; };
				if (!same(0, 1) && !same(1, 2) && !same(0, 2))
					soup.indices.insert(soup.indices.end(), tri.begin(), tri.end());
			}
		}
	}
	return soup;
}

// ---- minimal XML scanner: the files are machine-written and regular -------

struct Tag
{
	std::string_view name;
	std::string_view attrs;
	bool close = false;
	bool selfClose = false;
};

class Scanner
{
public:
	explicit Scanner(std::string_view text) : text_(text) {}

	// Next element tag; false at end of input.
	bool next(Tag& tag)
	{
		for (;;)
		{
			const std::size_t open = text_.find('<', pos_);
			if (open == std::string_view::npos)
				return false;
			if (open + 1 >= text_.size())
				return false;
			const char lead = text_[open + 1];
			if (lead == '?' || lead == '!')
			{
				const std::size_t end = text_.find('>', open);
				if (end == std::string_view::npos)
					return false;
				pos_ = end + 1;
				continue;
			}
			std::size_t cursor = open + 1;
			tag = {};
			if (text_[cursor] == '/')
			{
				tag.close = true;
				++cursor;
			}
			const std::size_t nameStart = cursor;
			while (cursor < text_.size() && !std::isspace(static_cast<unsigned char>(text_[cursor]))
				&& text_[cursor] != '>' && text_[cursor] != '/')
				++cursor;
			tag.name = text_.substr(nameStart, cursor - nameStart);
			const std::size_t attrStart = cursor;
			char quote = 0;
			while (cursor < text_.size() && (quote != 0 || text_[cursor] != '>'))
			{
				const char c = text_[cursor];
				if (quote != 0)
					quote = c == quote ? 0 : quote;
				else if (c == '"' || c == '\'')
					quote = c;
				++cursor;
			}
			if (cursor >= text_.size())
				return false;
			tag.attrs = text_.substr(attrStart, cursor - attrStart);
			tag.selfClose = !tag.attrs.empty() && tag.attrs.back() == '/';
			pos_ = cursor + 1;
			return true;
		}
	}

	// Text up to the closing tag of `name`; the closing tag is consumed.
	std::string_view textUntilClose(std::string_view name)
	{
		const std::string closing = "</" + std::string(name) + ">";
		const std::size_t end = text_.find(closing, pos_);
		if (end == std::string_view::npos)
			throw Error("unterminated <" + std::string(name) + ">");
		const std::string_view inner = text_.substr(pos_, end - pos_);
		pos_ = end + closing.size();
		return inner;
	}

private:
	std::string_view text_;
	std::size_t pos_ = 0;
};

std::string_view attribute(std::string_view attrs, std::string_view name)
{
	const std::string needle = std::string(name) + "=\"";
	std::size_t at = 0;
	while ((at = attrs.find(needle, at)) != std::string_view::npos)
	{
		if (at == 0 || std::isspace(static_cast<unsigned char>(attrs[at - 1])))
		{
			const std::size_t start = at + needle.size();
			return attrs.substr(start, attrs.find('"', start) - start);
		}
		at += needle.size();
	}
	return {};
}

std::array<double, 3> parseVec3(std::string_view text)
{
	std::array<double, 3> out{};
	std::istringstream in{ std::string(text) };
	for (double& value : out)
		if (!(in >> value))
			throw Error("collision vector with fewer than 3 values");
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
		if (c >= '0' && c <= '9')
			nibble = c - '0';
		else if (c >= 'a' && c <= 'f')
			nibble = c - 'a' + 10;
		else if (c >= 'A' && c <= 'F')
			nibble = c - 'A' + 10;
		else
			continue; // whitespace between lines
		if (high < 0)
			high = nibble;
		else
		{
			bytes.push_back(static_cast<char>(high * 16 + nibble));
			high = -1;
		}
	}
	return bytes;
}

enum class ShapeKind { Convex, TriMesh, Box, Capsule, Sphere, Plane };

struct RawShape
{
	ShapeKind kind = ShapeKind::Plane;
	Pose localPose;
	std::string meshData;
	std::array<double, 3> box{};
	double radius = 0.0;
	double height = 0.0;
};

bool shapeKindOf(std::string_view name, ShapeKind& kind)
{
	static constexpr std::pair<std::string_view, ShapeKind> kKinds[] = {
		{ "NxConvexShapeDesc", ShapeKind::Convex },
		{ "NxTriangleMeshShapeDesc", ShapeKind::TriMesh },
		{ "NxBoxShapeDesc", ShapeKind::Box },
		{ "NxCapsuleShapeDesc", ShapeKind::Capsule },
		{ "NxSphereShapeDesc", ShapeKind::Sphere },
		{ "NxPlaneShapeDesc", ShapeKind::Plane },
	};
	for (const auto& [tag, value] : kKinds)
		if (tag == name)
		{
			kind = value;
			return true;
		}
	return false;
}

RawShape rawShape(ShapeKind kind, std::string_view attrs)
{
	RawShape shape;
	shape.kind = kind;
	if (kind == ShapeKind::Box)
		shape.box = parseVec3(attribute(attrs, "dimensions"));
	else if (kind == ShapeKind::Capsule)
	{
		shape.radius = std::stod(std::string(attribute(attrs, "radius")));
		shape.height = std::stod(std::string(attribute(attrs, "height")));
	} else if (kind == ShapeKind::Sphere) {
		shape.radius = std::stod(std::string(attribute(attrs, "radius")));
	} else if (kind == ShapeKind::Convex || kind == ShapeKind::TriMesh) {
		shape.meshData = std::string(attribute(attrs, "meshData"));
	}
	return shape;
}

struct RawActor
{
	Pose globalPose;
	std::vector<RawShape> shapes;
};

} // namespace

CollisionModel parseCollisionXml(std::string_view text)
{
	std::map<std::string, Soup> meshes;
	std::vector<RawActor> actors;
	std::vector<std::string_view> stack;
	std::string meshId;
	bool sawCollection = false;

	Scanner scanner(text);
	Tag tag;
	while (scanner.next(tag))
	{
		if (tag.close)
		{
			if (!stack.empty())
				stack.pop_back();
			continue;
		}
		const std::string_view parent = stack.empty() ? std::string_view() : stack.back();
		ShapeKind kind;
		if (tag.name == "NxuPhysicsCollection")
			sawCollection = true;
		else if (tag.name == "NxConvexMeshDesc" || tag.name == "NxTriangleMeshDesc")
			meshId = std::string(attribute(tag.attrs, "id"));
		else if (tag.name == "cookedData" && !tag.selfClose)
		{
			const std::string_view hex = scanner.textUntilClose(tag.name);
			if (hex.find_first_not_of(" \t\r\n") != std::string_view::npos)
				meshes[meshId] = decodeCooked(decodeHex(hex));
			continue;
		}
		else if (tag.name == "NxActorDesc")
			actors.emplace_back();
		else if (tag.name == "globalPose" && parent == "NxActorDesc" && !actors.empty())
		{
			actors.back().globalPose = parsePose(scanner.textUntilClose(tag.name));
			continue;
		}
		else if (parent == "NxActorDesc" && shapeKindOf(tag.name, kind) && !actors.empty())
			actors.back().shapes.push_back(rawShape(kind, tag.attrs));
		else if (tag.name == "localPose" && parent == "NxShapeDesc" && !actors.empty()
			&& !actors.back().shapes.empty())
		{
			actors.back().shapes.back().localPose = parsePose(scanner.textUntilClose(tag.name));
			continue;
		}
		if (!tag.selfClose)
			stack.push_back(tag.name);
	}
	if (!sawCollection)
		throw Error("not an NxuPhysicsCollection");

	CollisionModel model;
	for (const RawActor& actor : actors)
	{
		for (const RawShape& shape : actor.shapes)
		{
			Soup soup;
			bool closed = true;
			switch (shape.kind)
			{
			case ShapeKind::Plane:
				++model.planes;
				continue;
			case ShapeKind::Box:
				soup = boxSoup(shape.box[0], shape.box[1], shape.box[2]);
				break;
			case ShapeKind::Capsule:
				soup = capsuleSoup(shape.radius, shape.height);
				break;
			case ShapeKind::Sphere:
				soup = capsuleSoup(shape.radius, 0.0);
				break;
			case ShapeKind::TriMesh:
				closed = false;
				[[fallthrough]];
			case ShapeKind::Convex:
			{
				const auto found = meshes.find(shape.meshData);
				if (found == meshes.end())
					continue;
				soup = found->second;
				break;
			}
			}
			const Pose pose = compose(actor.globalPose, shape.localPose);
			CollisionShape out;
			out.closed = closed;
			out.indices = std::move(soup.indices);
			for (const auto& point : soup.points)
			{
				const auto p = pose.apply(point);
				// Collision files are z-up: the game folds (x, y, z) -> (x, z, -y).
				out.vertices.push_back(static_cast<float>(p[0]));
				out.vertices.push_back(static_cast<float>(p[2]));
				out.vertices.push_back(static_cast<float>(-p[1]));
			}
			for (int j = 0; j < 3; ++j)
			{
				const double cx = pose.v[j];
				const double cy = pose.v[3 + j];
				const double cz = pose.v[6 + j];
				const double length = std::sqrt(cx * cx + cy * cy + cz * cz);
				out.axes[3 * j] = static_cast<float>(cx / length);
				out.axes[3 * j + 1] = static_cast<float>(cz / length);
				out.axes[3 * j + 2] = static_cast<float>(-cy / length);
			}
			out.actor = { static_cast<float>(actor.globalPose.v[9]), static_cast<float>(actor.globalPose.v[11]),
				static_cast<float>(-actor.globalPose.v[10]) };
			if (shape.kind == ShapeKind::Box)
				out.half = { static_cast<float>(shape.box[0]), static_cast<float>(shape.box[1]), static_cast<float>(shape.box[2]) };
			model.shapes.push_back(std::move(out));
		}
	}
	return model;
}

} // namespace kworld

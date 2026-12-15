// The triangles of an Ogre binary .mesh as one open collision shape (kenshi-ffmi.38: a map feature with no collision file cuts the navmesh
// with its drawn mesh). Format: docs/formats/COLLISION_FORMAT.md; the reference reader is tools/ogre_mesh.py (MeshSerializer v1.41, v1.8,
// v1.100: a chunk is u16 id, u32 length with its own 6 bytes; the header chunk has no length, only a line; a parent's length is not trusted,
// children are walked by id).
#include "kworld/collision_file.hpp"
#include "kworld/error.hpp"

#include <algorithm>
#include <cstring>

namespace kworld {

namespace {

constexpr std::uint16_t kHeader = 0x1000, kMesh = 0x3000, kSubmesh = 0x4000, kSubmeshOperation = 0x4010, kSubmeshBones = 0x4100,
	kSubmeshAlias = 0x4200, kGeometry = 0x5000, kDeclaration = 0x5100, kElement = 0x5110, kBuffer = 0x5200, kBufferData = 0x5210;
constexpr std::uint16_t kPosition = 1, kTriangleList = 4;

struct Reader
{
	std::string_view b;

	template <typename T> T at(std::size_t o) const
	{
		if (o + sizeof(T) > b.size())
			throw Error("ogre mesh: read past the end");
		T v;
		std::memcpy(&v, b.data() + o, sizeof(T));
		return v;
	}
	bool has(std::size_t o) const { return o + 6 <= b.size(); }
	std::uint16_t id(std::size_t o) const { return at<std::uint16_t>(o); }
	std::size_t size(std::size_t o) const
	{
		const std::uint32_t n = at<std::uint32_t>(o + 2);
		if (n < 6 || o + n > b.size())
			throw Error("ogre mesh: bad chunk length");
		return n;
	}
	std::size_t line(std::size_t o) const
	{
		const std::size_t e = b.find('\n', o);
		if (e == std::string_view::npos)
			throw Error("ogre mesh: unterminated string");
		return e + 1;
	}
};

// M_GEOMETRY at `o`: its positions; `o` moves past its last child
std::vector<float> geometry(const Reader& r, std::size_t& o)
{
	struct Element { std::uint16_t source, type, semantic, offset, index; };
	struct Buffer { std::uint16_t bind = 0, vertexSize = 0; std::size_t data = 0, bytes = 0; };
	const std::uint32_t count = r.at<std::uint32_t>(o + 6);
	std::vector<Element> elements;
	std::vector<Buffer> buffers;
	std::size_t p = o + 10;
	while (r.has(p) && (r.id(p) == kDeclaration || r.id(p) == kBuffer))
	{
		const std::size_t end = p + r.size(p);
		if (r.id(p) == kDeclaration)
		{
			for (std::size_t q = p + 6; q + 6 <= end && r.id(q) == kElement; q += r.size(q))
				elements.push_back({ r.at<std::uint16_t>(q + 6), r.at<std::uint16_t>(q + 8), r.at<std::uint16_t>(q + 10), r.at<std::uint16_t>(q + 12), r.at<std::uint16_t>(q + 14) });
		} else {
			Buffer buffer;
			buffer.bind = r.at<std::uint16_t>(p + 6);
			buffer.vertexSize = r.at<std::uint16_t>(p + 8);
			if (p + 16 <= end && r.id(p + 10) == kBufferData)
			{
				buffer.data = p + 16;
				buffer.bytes = r.size(p + 10) - 6;
				buffers.push_back(buffer);
			}
		}
		p = end;
	}
	o = p;
	std::vector<float> positions;
	for (const Element& e : elements)
	{
		if (e.semantic != kPosition || e.index != 0)
			continue;
		for (const Buffer& buffer : buffers)
		{
			if (buffer.bind != e.source)
				continue;
			if (buffer.vertexSize == 0 || static_cast<std::size_t>(count) * buffer.vertexSize > buffer.bytes || e.offset + 12u > buffer.vertexSize)
				throw Error("ogre mesh: vertex buffer too short");
			positions.resize(static_cast<std::size_t>(count) * 3);
			for (std::size_t i = 0; i < count; ++i)
				for (std::size_t k = 0; k < 3; ++k)
					positions[i * 3 + k] = r.at<float>(buffer.data + i * buffer.vertexSize + e.offset + k * 4);
			return positions;
		}
	}
	return positions;
}

} // namespace

CollisionModel parseOgreMeshShell(std::string_view bytes)
{
	const Reader r{ bytes };
	if (bytes.size() < 8 || r.id(0) != kHeader)
		throw Error("ogre mesh: no header");
	std::size_t p = r.line(2);
	while (r.has(p) && r.id(p) != kMesh)
		p += r.size(p);
	if (!r.has(p))
		throw Error("ogre mesh: no mesh chunk");
	p += 7; // the chunk's header and its "skeletally animated" byte
	struct Sub
	{
		bool shared = false;
		std::uint16_t operation = kTriangleList;
		std::vector<std::uint32_t> indices;
		std::vector<float> own;
	};
	std::vector<Sub> subs;
	std::vector<float> shared;
	while (r.has(p))
	{
		const std::uint16_t id = r.id(p);
		if (id == kSubmesh)
		{
			Sub sub;
			std::size_t q = r.line(p + 6); // the material name
			sub.shared = r.at<std::uint8_t>(q) != 0;
			const std::uint32_t count = r.at<std::uint32_t>(q + 1);
			const bool wide = r.at<std::uint8_t>(q + 5) != 0;
			q += 6;
			if (static_cast<std::size_t>(count) * (wide ? 4 : 2) > bytes.size() - std::min(q, bytes.size()))
				throw Error("ogre mesh: index count past the end"); // before the resize: a bad count is an Error, never a bad_alloc
			sub.indices.resize(count);
			for (std::uint32_t i = 0; i < count; ++i)
				sub.indices[i] = wide ? r.at<std::uint32_t>(q + i * 4ull) : r.at<std::uint16_t>(q + i * 2ull);
			q += static_cast<std::size_t>(count) * (wide ? 4 : 2);
			while (r.has(q) && (r.id(q) == kGeometry || r.id(q) == kSubmeshOperation || r.id(q) == kSubmeshBones || r.id(q) == kSubmeshAlias))
			{
				if (r.id(q) == kGeometry)
				{
					sub.own = geometry(r, q);
					continue;
				}
				if (r.id(q) == kSubmeshOperation)
					sub.operation = r.at<std::uint16_t>(q + 6);
				q += r.size(q);
			}
			p = q;
			subs.push_back(std::move(sub));
		} else if (id == kGeometry) {
			shared = geometry(r, p);
		} else {
			const std::uint32_t n = r.at<std::uint32_t>(p + 2);
			if (n < 6 || p + n > bytes.size())
				break;
			p += n;
		}
	}
	CollisionShape shape; // open: a drawn mesh need not be closed, and its winding is the exporter's
	for (const Sub& sub : subs)
	{
		if (sub.operation != kTriangleList)
			continue;
		const std::vector<float>& positions = sub.shared ? shared : sub.own;
		const std::uint32_t base = static_cast<std::uint32_t>(shape.vertices.size() / 3);
		for (std::size_t i = 0; i + 2 < sub.indices.size(); i += 3)
		{
			if (sub.indices[i] * 3ull + 2 >= positions.size() || sub.indices[i + 1] * 3ull + 2 >= positions.size() || sub.indices[i + 2] * 3ull + 2 >= positions.size())
				throw Error("ogre mesh: index past the vertices");
			for (std::size_t k = 0; k < 3; ++k)
				shape.indices.push_back(base + sub.indices[i + k]);
		}
		shape.vertices.insert(shape.vertices.end(), positions.begin(), positions.end());
	}
	if (shape.indices.empty())
		throw Error("ogre mesh: no triangles");
	CollisionModel model;
	model.shapes.push_back(std::move(shape));
	return model;
}

} // namespace kworld

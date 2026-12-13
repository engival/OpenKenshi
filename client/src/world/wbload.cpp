#include "world/worldbuildings.hpp"
#include "world/madewalldraw.hpp"
#include "world/worldbuildings_internal.hpp"
#include "app/config.hpp"
#include "app/eventlog.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <system_error>
#ifdef __linux__
#include <fcntl.h>
#include <unistd.h>
#endif

#include "interiormask.glsl.h"
#include "kworld/coords.hpp"
#include "mesh.glsl.h"
#include "stb_image.h"

namespace
{
constexpr size_t kMaxMeshes = 2500, kMaxTextures = 1200;
constexpr int kWorkers = 4;

#ifdef KCLIENT_DEV_TOOLS
[[maybe_unused]] double steadyNow() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

// KCLIENT_COLD_READ (popin, kenshi-k16.2.258.2): drop the file's pages from the page cache just before it is read, so a run measures a cold
// disk as the user's first launch does. Only this file's pages; the game data is read-only, so nothing is written back or lost.
void coldEvict(const std::string& path)
{
#if defined(__linux__)
	const char* e = getenv("KCLIENT_COLD_READ");
	if (!e || !*e || *e == '0') { return; }
	const int fd = ::open(path.c_str(), O_RDONLY);
	if (fd < 0) { return; }
	posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
	::close(fd);
#else
	(void)path;
#endif
}
#endif
}

using namespace wbi;

void WorldBuildings::init(const ResourceIndex* res, const MaterialLib* mats)
{
	res_ = res;
	mats_ = mats;
	shd_ = sg_make_shader(building_shader_desc(sg_query_backend()));
	sg_pipeline_desc pd = {};
	pd.shader = shd_;
	pd.layout.buffers[1].step_func = SG_VERTEXSTEP_PER_INSTANCE;
	pd.layout.buffers[1].stride = kInstanceBytes;
	pd.layout.attrs[ATTR_building_position] = { .buffer_index = 0, .offset = 0, .format = SG_VERTEXFORMAT_FLOAT3 };
	pd.layout.attrs[ATTR_building_normal] = { .buffer_index = 0, .offset = 12, .format = SG_VERTEXFORMAT_FLOAT3 };
	pd.layout.attrs[ATTR_building_texcoord0] = { .buffer_index = 0, .offset = 24, .format = SG_VERTEXFORMAT_FLOAT2 };
	pd.layout.attrs[ATTR_building_colour] = { .buffer_index = 0, .offset = 32, .format = SG_VERTEXFORMAT_UBYTE4N };
	pd.layout.attrs[ATTR_building_tangent] = { .buffer_index = 0, .offset = 36, .format = SG_VERTEXFORMAT_FLOAT4 };
	pd.layout.attrs[ATTR_building_inst_pos] = { .buffer_index = 1, .offset = 0, .format = SG_VERTEXFORMAT_FLOAT4 };
	pd.layout.attrs[ATTR_building_inst_quat] = { .buffer_index = 1, .offset = 16, .format = SG_VERTEXFORMAT_FLOAT4 };
	pd.layout.attrs[ATTR_building_inst_stretch] = { .buffer_index = 1, .offset = 32, .format = SG_VERTEXFORMAT_FLOAT4 };
	pd.layout.buffers[0].stride = kVertexBytes;
	pd.index_type = SG_INDEXTYPE_UINT32;
	pd.depth.compare = SG_COMPAREFUNC_LESS_EQUAL;
	pd.depth.write_enabled = true;
	pd.cull_mode = SG_CULLMODE_NONE;
	pd.label = "buildings";
	pip_ = sg_make_pipeline(&pd);
	// Single-sided parts (cullsBackFaces: the exterior shell with its window panes, and interior parts) cull back faces, as the exe's StaticObject does (kenshi-rwh.131,
	// Outpost panes kenshi-k16.2.211.3): the side drawn is the outside, so a camera outside sees a pane and one inside the room sees through it, and interior ceilings
	// and the wall faces turned away from a camera looking in stop hiding the room. The label keeps "interior" (that case came first).
	pd.cull_mode = SG_CULLMODE_BACK;
	pd.face_winding = SG_FACEWINDING_CCW;
	pd.label = "buildings-interior";
	pipInterior_ = sg_make_pipeline(&pd);
	// The interior mask (renderMask): the hulls into the RG16F mask target, back faces into G then front faces into R, no depth, no texture
	// (interiormask.material: two render_scene passes at the STENCIL queues, colour_write g / r).
	{
		maskShd_ = sg_make_shader(interiormask_shader_desc(sg_query_backend()));
		sg_pipeline_desc md = {};
		md.shader = maskShd_;
		md.layout.buffers[0].stride = kVertexBytes;
		md.layout.buffers[1].stride = kInstanceBytes;
		md.layout.buffers[1].step_func = SG_VERTEXSTEP_PER_INSTANCE;
		md.layout.attrs[ATTR_interiormask_position] = { .buffer_index = 0, .offset = 0, .format = SG_VERTEXFORMAT_FLOAT3 };
		md.layout.attrs[ATTR_interiormask_inst_pos] = { .buffer_index = 1, .offset = 0, .format = SG_VERTEXFORMAT_FLOAT4 };
		md.layout.attrs[ATTR_interiormask_inst_quat] = { .buffer_index = 1, .offset = 16, .format = SG_VERTEXFORMAT_FLOAT4 };
		md.layout.attrs[ATTR_interiormask_inst_stretch] = { .buffer_index = 1, .offset = 32, .format = SG_VERTEXFORMAT_FLOAT4 };
		md.index_type = SG_INDEXTYPE_UINT32;
		md.colors[0].pixel_format = SG_PIXELFORMAT_RG16F;
		md.depth.pixel_format = SG_PIXELFORMAT_NONE;
		md.face_winding = SG_FACEWINDING_CCW;	// the meshes' convention, as pipInterior_
		// The decoded windings are mirrored against the game's, so the face sokol keeps as BACK is the hull's far side (measured on the Hub bar's mask:
		// G 129.0 against R 130.1 at the centre pixel before this swap). G = far, R = near, the order basic.hlsl CLIP_INTERIOR expects.
		md.cull_mode = SG_CULLMODE_BACK;	// the far faces of a hull
		md.colors[0].write_mask = SG_COLORMASK_G;
		md.label = "interior-mask-back";
		pipMaskBack_ = sg_make_pipeline(&md);
		md.cull_mode = SG_CULLMODE_FRONT;	// the near faces
		md.colors[0].write_mask = SG_COLORMASK_R;
		md.label = "interior-mask-front";
		pipMaskFront_ = sg_make_pipeline(&md);
	}
	// peeked parts (renderGlass): their nearest surface into the depth buffer first (any winding, like pip_), then blended over what is drawn at
	// exactly that depth, so one even layer and no walls stacked behind it
	pd.cull_mode = SG_CULLMODE_NONE;
	pd.colors[0].write_mask = SG_COLORMASK_NONE;
	pd.label = "buildings-glass-depth";
	pipGlassDepth_ = sg_make_pipeline(&pd);
	pd.colors[0].write_mask = SG_COLORMASK_RGBA;
	pd.depth.write_enabled = false;
	pd.depth.compare = SG_COMPAREFUNC_EQUAL;
	pd.colors[0].blend = { .enabled = true, .src_factor_rgb = SG_BLENDFACTOR_SRC_ALPHA, .dst_factor_rgb = SG_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
		.src_factor_alpha = SG_BLENDFACTOR_ZERO, .dst_factor_alpha = SG_BLENDFACTOR_ONE };
	pd.label = "buildings-glass";
	pipGlass_ = sg_make_pipeline(&pd);
	// the cut-away flip fade (renderFlip): the faces pipInterior_ drops, blended in at the depth test, no depth write
	pd.depth.compare = SG_COMPAREFUNC_LESS_EQUAL;
	pd.cull_mode = SG_CULLMODE_FRONT;
	pd.label = "buildings-flip";
	pipFlip_ = sg_make_pipeline(&pd);
	pd.colors[0].blend = {};
	pd.depth.compare = SG_COMPAREFUNC_LESS_EQUAL;
	pd.depth.write_enabled = true;
	pd.cull_mode = SG_CULLMODE_NONE;
	pd.face_winding = SG_FACEWINDING_CCW;
	// the cursor ID pass (renderIds): the same vertices, only where they made the scene's depth (EQUAL), into the RGBA32F ID target
	{
		sg_pipeline_desc ip = pd;
		idShd_ = sg_make_shader(building_id_shader_desc(sg_query_backend()));
		ip.shader = idShd_;
		ip.depth.compare = SG_COMPAREFUNC_EQUAL;
		ip.depth.write_enabled = false;
		ip.colors[0].pixel_format = SG_PIXELFORMAT_RGBA32F;
		ip.colors[0].write_mask = SG_COLORMASK_RGBA;
		ip.label = "buildings-id";
		pipId_ = sg_make_pipeline(&ip);
		ip.cull_mode = SG_CULLMODE_BACK;
		ip.label = "buildings-id-interior";
		pipIdInterior_ = sg_make_pipeline(&ip);
	}
	shadowShd_ = sg_make_shader(building_shadow_shader_desc(sg_query_backend()));
	pd.shader = shadowShd_;
	pd.layout.attrs[ATTR_building_shadow_position] = { .buffer_index = 0, .offset = 0, .format = SG_VERTEXFORMAT_FLOAT3 };
	pd.layout.attrs[ATTR_building_shadow_normal] = { .buffer_index = 0, .offset = 12, .format = SG_VERTEXFORMAT_FLOAT3 };
	pd.layout.attrs[ATTR_building_shadow_texcoord0] = { .buffer_index = 0, .offset = 24, .format = SG_VERTEXFORMAT_FLOAT2 };
	pd.layout.attrs[ATTR_building_shadow_colour] = { .buffer_index = 0, .offset = 32, .format = SG_VERTEXFORMAT_UBYTE4N };
	pd.layout.attrs[ATTR_building_shadow_tangent] = { .buffer_index = 0, .offset = 36, .format = SG_VERTEXFORMAT_FLOAT4 };
	pd.layout.attrs[ATTR_building_shadow_inst_pos] = { .buffer_index = 1, .offset = 0, .format = SG_VERTEXFORMAT_FLOAT4 };
	pd.layout.attrs[ATTR_building_shadow_inst_quat] = { .buffer_index = 1, .offset = 16, .format = SG_VERTEXFORMAT_FLOAT4 };
	pd.layout.attrs[ATTR_building_shadow_inst_stretch] = { .buffer_index = 1, .offset = 32, .format = SG_VERTEXFORMAT_FLOAT4 };
	pd.colors[0].pixel_format = SG_PIXELFORMAT_NONE;
	pd.color_count = 0;
	pd.depth.pixel_format = SG_PIXELFORMAT_DEPTH;
	pd.sample_count = 1;
	pd.label = "buildings-shadow";
	shadowPip_ = sg_make_pipeline(&pd);
	sg_sampler_desc sd = {};
	sd.min_filter = sd.mag_filter = sd.mipmap_filter = SG_FILTER_LINEAR;
	sd.wrap_u = sd.wrap_v = SG_WRAP_REPEAT;
	sd.max_anisotropy = 8;
	smp_ = sg_make_sampler(&sd);
	const uint32_t grey = 0xff9a9a9a;
	sg_image_desc id = {};
	id.width = id.height = 1;
	id.pixel_format = SG_PIXELFORMAT_RGBA8;
	id.data = { &grey, sizeof grey };
	greyImg_ = sg_make_image(&id);
	sg_view_desc vd = {};
	vd.texture.image = greyImg_;
	grey_ = sg_make_view(&vd);
	blood_ = grey_;
	const uint32_t flat = 0xffff8080;	// a flat normal map (0, 0, 1), alpha 1: for parts and submeshes without one
	id.data = { &flat, sizeof flat };
	flatImg_ = sg_make_image(&id);
	vd.texture.image = flatImg_;
	flat_ = sg_make_view(&vd);
	// the dust coat's noise (the game binds Turbulent.dds as the `dust` unit of every DUST material; kenshi-inspect findings/surface_dust_coat.md)
	{
		const std::string path = res_->find("Turbulent.dds");
		DdsImage dds;
		std::string err;
		if (path.empty() || !dds_load(path, dds, err)) { fprintf(stderr, "kclient: buildings: dust noise Turbulent.dds not loaded (%s): the dust coat draws grey noise\n", path.empty() ? "not found" : err.c_str()); }
		else { dustImg_ = dds_make_image(dds, "dust-noise"); }
		vd.texture.image = dustImg_;
		dust_ = sg_query_image_state(dustImg_) == SG_RESOURCESTATE_VALID ? sg_make_view(&vd) : grey_;
	}
	// a ground severed limb's blood map (character.material SeveredLimb: materials/bloody.png, wrap), the same file the body shader binds (characters.cpp)
	{
		const std::string path = res_->find("bloody.png");
		int w = 0, h = 0, comp = 0;
		stbi_uc* px = path.empty() ? nullptr : stbi_load(path.c_str(), &w, &h, &comp, 4);
		if (px)
		{
			id.width = w;
			id.height = h;
			id.data = { px, (size_t)w * h * 4 };
			id.label = "limb-blood";
			bloodImg_ = sg_make_image(&id);
			stbi_image_free(px);
			vd.texture.image = bloodImg_;
			blood_ = sg_make_view(&vd);
		}
		else { fprintf(stderr, "kclient: buildings: blood map bloody.png not loaded (%s): a severed limb draws without blood\n", path.empty() ? "not found" : "unreadable png"); }
	}
	sg_buffer_desc bd = {};
	bd.usage.vertex_buffer = true;
	bd.usage.write_transient = true;
	bd.size = kMaxInstances * kInstanceBytes;
	bd.label = "building-instances";
	instBuf_ = sg_make_buffer(&bd);
#ifdef KCLIENT_DEV_TOOLS
	{	// the pop-in measurement (kenshi-k16.2.258.2): off unless asked for by the run or by `dump popin`
		const char* on = getenv("KCLIENT_POPIN");
		popin.on = on && *on && *on != '0';
		const char* cold = getenv("KCLIENT_COLD_READ");
		popin.cold = cold && *cold && *cold != '0';
	}
#endif
	for (int i = 0; i < kWorkers; i++) { threads_.emplace_back([this] { worker(); }); }
}

void WorldBuildings::stopThreads()
{
	{
		std::lock_guard<std::mutex> lk(mu_);
		quit_ = true;
	}
	jobCv_.notify_all();
	const auto t0 = std::chrono::steady_clock::now();
	lightbake::cancel();	// an in-flight probe/sun bake stops at its next chunk: the joins below take milliseconds
	for (std::thread& t : threads_) { if (t.joinable()) { t.join(); } }
	if (probeThread_.joinable()) { probeThread_.join(); }
	if (occThread_.joinable()) { occThread_.join(); }
	if (sunThread_.joinable()) { sunThread_.join(); }
	threads_.clear();
	fprintf(stderr, "kclient: worldbuildings threads stopped in %lld ms\n", (long long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
}

void WorldBuildings::shutdown()
{
	stopThreads();
	// cleanup(), the render thread after rq::flushAll: every create has run, every evict's destroy too (their Handles are not in the entries any more)
	for (MeshEntry& m : meshes_) { if (m.gpu.ready()) { sg_destroy_buffer(m.gpu.get().vbuf); sg_destroy_buffer(m.gpu.get().ibuf); } }
	for (TexEntry& t : textures_) { if (t.gpu.ready() && t.gpu.get().view.id != SG_INVALID_ID) { sg_destroy_view(t.gpu.get().view); sg_destroy_image(t.gpu.get().img); } }
	for (PartRt& rt : partRt_) { if (rt.openIbuf.ready()) { sg_destroy_buffer(rt.openIbuf.get()); } }
	uploading_.clear();
	meshes_.clear();
	textures_.clear();
	sg_destroy_buffer(instBuf_);
	sg_destroy_view(grey_);
	sg_destroy_image(greyImg_);
	sg_destroy_view(flat_);
	sg_destroy_image(flatImg_);
	if (dust_.id != grey_.id) { sg_destroy_view(dust_); }
	sg_destroy_image(dustImg_);
	if (blood_.id != grey_.id) { sg_destroy_view(blood_); }
	sg_destroy_image(bloodImg_);
	sg_destroy_sampler(smp_);
	sg_destroy_pipeline(shadowPip_);
	sg_destroy_shader(shadowShd_);
	sg_destroy_pipeline(pip_);
	sg_destroy_pipeline(pipInterior_);
	sg_destroy_pipeline(pipGlassDepth_);
	sg_destroy_pipeline(pipGlass_);
	sg_destroy_pipeline(pipFlip_);
	sg_destroy_shader(shd_);
	sg_destroy_pipeline(pipMaskFront_);
	sg_destroy_pipeline(pipMaskBack_);
	sg_destroy_shader(maskShd_);
	sg_destroy_pipeline(pipId_);
	sg_destroy_pipeline(pipIdInterior_);
	sg_destroy_shader(idShd_);
}

void WorldBuildings::setData(BuildingSet&& data)
{
	dataGen_++;
	setDataGen_++;
	meshParts_.clear();
	groundDirtyAll();
	topBoxGen_++;
	data_ = std::move(data);
	for (PartRt& rt : partRt_) { if (rt.openHas) { rq::push("buildings.open-free", [h = rt.openIbuf] { sg_destroy_buffer(h.get()); }, rq::Lane::kFrame); } }
	partRt_.assign(data_.parts.size(), PartRt());
	partStamp_.assign(data_.parts.size(), 0);
	partScore_.assign(data_.parts.size(), 0.0f);
	motion_.assign(data_.parts.size(), Motion());
	turning_.clear();
	for (uint32_t pid = 0; pid < data_.parts.size(); pid++)
	{
		if (data_.parts[pid].aimed || spinning(data_.parts[pid])) { turning_.push_back(pid); }
	}
	binfo_.clear();
	stairs_.clear();
	furnFloor_.assign(data_.instances.size(), -2);
	floor_ = FloorStatus();
	focus_ = -1;
	cuts_.clear();
	staticCount_ = data_.instances.size();
	propList_.clear();
	propMeshes_.clear();
	propLayout_.clear();
	furnGrid_.clear();
	layoutPieces_.clear();
	topLevel_.clear();
	topFloors_.clear();
	for (size_t i = 0; i < staticCount_; i++)
	{
		if (data_.instances[i].parent >= 0 && !data_.instances[i].door && data_.instances[i].partCount > 0) { furnGrid_[furnKey(data_.instances[i].x, data_.instances[i].z)].push_back((uint32_t)i); }
		if (data_.instances[i].parent >= 0 && data_.instances[i].key != 0) { layoutPieces_.emplace(std::make_pair(data_.instances[i].key, data_.instances[i].piece), (uint32_t)i); }	// the wire's container tail names it
		if (!data_.instances[i].feature && data_.instances[i].parent < 0)
		{
			topLevel_.push_back((uint32_t)i);
			if (data_.instances[i].maxFloor != 0) { topFloors_.push_back((uint32_t)i); }
		}
	}
}

void WorldBuildings::setProps(const std::vector<Prop>& props)
{
	dataGen_++;
	data_.instances.resize(staticCount_);
	editorInstance_ = -1;	// the editor platform comes back below, if it is on
	propList_.clear();
	propMeshes_.clear();
	propLayout_.clear();
	std::erase_if(construction_, [this](const auto& kv) { return kv.first >= staticCount_; });	// the last call's player buildings
	for (const Prop& p : props)
	{
		if (p.hasPiece && p.pieceBuilding != 0)	// a container the sim names a layout piece for (SIMLINK kind 3 tail): that piece draws and picks it, never a mesh of its own
		{
			if (const int instance = layoutPieceInstance(p.pieceBuilding, p.pieceIndex); instance >= 0)
			{
				propMeshes_[p.id] = (uint32_t)instance;
				propLayout_.insert(p.id);
				continue;
			}
		}
		if (p.building)	// a player's building: the record's shell parts as a placement of it is drawn, its construction cut from the progress
	{
		const auto shell = data_.shells.find(p.sid);
		if (shell == data_.shells.end()) { continue; }
		BuildingInstance b;
		b.x = p.pos[0]; b.y = p.pos[1]; b.z = p.pos[2];
		b.ground = (float)p.pos[1];
		b.qw = p.rot[0]; b.qx = p.rot[1]; b.qy = p.rot[2]; b.qz = p.rot[3];
		b.firstPart = shell->second.first;
		b.partCount = shell->second.count;
		b.height = shell->second.height;
		b.nameId = shell->second.nameId;
		b.firstNode = shell->second.firstNode;	// the use nodes by the BUILDING's own id (machineSlot space 1)
		b.nodeCount = shell->second.nodeCount;
		b.animation = shell->second.animation;
		const uint32_t index = (uint32_t)data_.instances.size();
		propMeshes_[p.id] = index;
		propList_.push_back(index);
		data_.instances.push_back(b);
		if (p.tint >= 0) { data_.instances.back().tint = p.tint; }
		else { setConstruction(index, p.progress); }
		continue;
	}
		const auto cell = data_.cells.find(kworld::zoneIndexOf(kworld::zoneCellOf(p.pos[0], p.pos[2])));
		int placed = -1;
		if (cell != data_.cells.end() && !p.item && (p.placedOnly || (p.hasPiece && p.pieceBuilding != 0)))	// a producer, or a container the tail names a placement (building != 0, piece 0xFFFF); a stand-in (building 0) draws its own mesh
		{
			for (const uint32_t i : cell->second)
			{
				const BuildingInstance& b = data_.instances[i];
				if ((!b.feature || p.placedOnly) && b.parent < 0 && std::hypot(b.x - p.pos[0], b.z - p.pos[2]) < 1.0) { placed = (int)i; break; }
			}
		}
		if (placed >= 0) { propMeshes_[p.id] = (uint32_t)placed; continue; }
		if (p.placedOnly) { continue; }
		const auto& set = p.item ? data_.items : data_.storage;
		const auto range = set.find(p.sid);
		if (range == set.end()) { continue; }
		BuildingInstance b;
		b.x = p.pos[0]; b.y = p.pos[1]; b.z = p.pos[2];
		b.ground = (float)p.pos[1];
		b.prop = true;
		b.propCut = p.cut;
		if (p.limb)	// a severed limb: the wire's tint, and its bone scale as the per-axis stretch (mesh.glsl inst_vs applies it to the mesh)
		{
			b.limb = true;
			std::copy(p.limbSkin, p.limbSkin + 3, b.limbSkin);
			std::copy(p.limbBlood, p.limbBlood + 3, b.limbBlood);
			for (int k = 0; k < 3; k++) { b.stretch[k] = p.limbScale[k]; }
		}
		b.qw = std::cos(p.yaw * 0.5f);
		b.qy = std::sin(p.yaw * 0.5f);
		b.firstPart = range->second.first;
		b.partCount = range->second.count;
		propMeshes_[p.id] = (uint32_t)data_.instances.size();
		propList_.push_back((uint32_t)data_.instances.size());
		data_.instances.push_back(b);
	}
	if (editorOn_ && data_.editorPlatformRef >= 0)
	{
		BuildingInstance b;
		b.x = editorPos_[0]; b.y = editorPos_[1]; b.z = editorPos_[2];
		b.ground = (float)editorPos_[1];
		b.qw = editorQ_[0]; b.qx = editorQ_[1]; b.qy = editorQ_[2]; b.qz = editorQ_[3];
		b.firstPart = (uint32_t)data_.editorPlatformRef;
		b.partCount = 1;
		editorInstance_ = (int)data_.instances.size();	// setEditor moves it in place after this (the editor's orbit)
		propList_.push_back((uint32_t)data_.instances.size());
		data_.instances.push_back(b);
	}
}

// ---- workers ----

void WorldBuildings::queue(bool isMesh, int id, const std::string& path, float prio, std::shared_ptr<const MeshClip> clip)
{
	outstanding_++;
	{
		std::lock_guard<std::mutex> lk(mu_);
		jobs_.push_back({ isMesh, id, path, prio, std::move(clip) });
	}
	jobCv_.notify_one();
}

// The score of the part's resource this frame (the lowest of the parts needing it), also the stream lane's order for its create (rq::Prio).
void WorldBuildings::noteScore(float& score, uint64_t& scoreFrame, rq::Prio& p, float s)
{
	if (scoreFrame != frame_) { scoreFrame = frame_; score = s; } else { score = std::min(score, s); }
	p.want.store(score, std::memory_order_relaxed);
}

// The decodes still queued take the entries' scores of this frame (a resource no part wants now sinks behind every wanted one): the workers take
// the best queued job, so the order follows the camera (kenshi-k16.2.258.3). A scan of the queue, no sort.
void WorldBuildings::rerank()
{
	std::lock_guard<std::mutex> lk(mu_);
	for (Job& j : jobs_)
	{
		const float s = j.isMesh ? meshes_[j.id].score : textures_[j.id].score;
		const uint64_t f = j.isMesh ? meshes_[j.id].scoreFrame : textures_[j.id].scoreFrame;
		const bool pin = j.isMesh ? meshes_[j.id].pinned : textures_[j.id].pinned;
		const float ps = j.isMesh ? meshes_[j.id].pscore : textures_[j.id].pscore;
		j.prio = f == frame_ ? s : pin ? ps : s + 1e7f;	// a pinned one no part needs now keeps its precache place (past every real score)
	}
	for (const auto& [isMesh, id] : uploading_)	// the creates waiting in the stream lane: the same, through their rq::Prio
	{
		if (isMesh) { MeshEntry& m = meshes_[id]; if (m.scoreFrame != frame_) { m.prio->want.store(m.pinned ? m.pscore : m.score + 1e7f, std::memory_order_relaxed); } }
		else { TexEntry& t = textures_[id]; if (t.scoreFrame != frame_) { t.prio->want.store(t.pinned ? t.pscore : t.score + 1e7f, std::memory_order_relaxed); } }
	}
}

// Per-vertex tangents from the UVs, for meshes without a tangent element: each triangle's u direction summed (area-weighted), made
// orthogonal to the normal; w = +1 when cross(tangent, normal) runs along the triangles' v direction, else -1.
static void uvTangents(const ogre::Geometry& g, const std::vector<uint32_t>& tris, const std::vector<float>& normals, std::vector<float>& out)
{
	std::vector<float> bi((size_t)g.count * 3, 0.0f);
	for (size_t i = 0; i + 2 < tris.size(); i += 3)
	{
		const uint32_t ia = tris[i], ib = tris[i + 1], ic = tris[i + 2];
		const float* a = &g.pos[ia * 3], *b = &g.pos[ib * 3], *c = &g.pos[ic * 3];
		const float* ta = &g.uv[ia * 2], *tb = &g.uv[ib * 2], *tc = &g.uv[ic * 2];
		const float e1[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] }, e2[3] = { c[0] - a[0], c[1] - a[1], c[2] - a[2] };
		const float du1 = tb[0] - ta[0], dv1 = tb[1] - ta[1], du2 = tc[0] - ta[0], dv2 = tc[1] - ta[1];
		const float det = du1 * dv2 - du2 * dv1;
		if (std::fabs(det) < 1e-12f) { continue; }
		const float r = 1.0f / det;
		for (int k = 0; k < 3; k++)
		{
			const float t = (e1[k] * dv2 - e2[k] * dv1) * r, u = (e2[k] * du1 - e1[k] * du2) * r;
			for (const uint32_t vi : { ia, ib, ic }) { out[vi * 4 + k] += t; bi[vi * 3 + k] += u; }
		}
	}
	for (uint32_t i = 0; i < g.count; i++)
	{
		float* t = &out[(size_t)i * 4];
		const float* n = &normals[(size_t)i * 3];
		const float nl = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
		if (nl < 1e-12f) { t[0] = t[1] = t[2] = 0.0f; continue; }
		const float nn[3] = { n[0] / nl, n[1] / nl, n[2] / nl };
		const float d = t[0] * nn[0] + t[1] * nn[1] + t[2] * nn[2];
		for (int k = 0; k < 3; k++) { t[k] -= nn[k] * d; }
		const float tl = std::sqrt(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]);
		if (tl < 1e-12f) { t[0] = t[1] = t[2] = 0.0f; continue; }	// a degenerate frame: the shader keeps the geometric normal
		for (int k = 0; k < 3; k++) { t[k] /= tl; }
		const float c[3] = { t[1] * nn[2] - t[2] * nn[1], t[2] * nn[0] - t[0] * nn[2], t[0] * nn[1] - t[1] * nn[0] };
		const float* b = &bi[(size_t)i * 3];
		t[3] = c[0] * b[0] + c[1] * b[1] + c[2] * b[2] < 0.0f ? -1.0f : 1.0f;
	}
}

bool WorldBuildings::decodeMesh(const std::string& path, MeshCpu& out, const MeshClip* clip, madewall::Store* made)
{
	ogre::Mesh mesh;
	std::string err;
	bool cut = false;
	size_t wallSite = 0, wallTile = 0, wallGroup = 0;
	const bool madeWall = madewall::Store::parse(path, wallSite, wallTile, wallGroup);	// a made wall's piece: made in memory from the wall's art, never a file (kenshi-k16.2.566)
	if (madeWall) { if (!made || !made->decode(wallSite, wallTile, wallGroup, mesh)) { return false; } }
	else if (!ogre::load(path, mesh, err)) { return false; }
	if (!mesh.vertexBounds(out.bmin, out.bmax)) { return false; }
	for (const ogre::Submesh& sm : mesh.submeshes)
	{
		const ogre::Geometry& g = mesh.geometry(sm);
		std::vector<uint32_t> tris = sm.triangleList();
		if (tris.empty() || g.count == 0) { continue; }
		std::vector<float> normals = g.normal;
		if (normals.empty())	// area-weighted vertex normals
		{
			normals.assign((size_t)g.count * 3, 0.0f);
			for (size_t i = 0; i + 2 < tris.size(); i += 3)
			{
				const float* a = &g.pos[tris[i] * 3], *b = &g.pos[tris[i + 1] * 3], *c = &g.pos[tris[i + 2] * 3];
				const float u[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] }, v[3] = { c[0] - a[0], c[1] - a[1], c[2] - a[2] };
				const float n[3] = { u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0] };
				for (int k = 0; k < 3; k++) { for (int j = 0; j < 3; j++) { normals[tris[i + k] * 3 + j] += n[j]; } }
			}
		}
		// tangent xyz + handedness w (objects.hlsl:40 binormal = cross(tangent, normal) x w): the mesh's own, else from the UVs
		std::vector<float> tangents((size_t)g.count * 4, 0.0f);
		if (g.tangentComps >= 3)
		{
			for (uint32_t i = 0; i < g.count; i++)
			{
				memcpy(&tangents[(size_t)i * 4], &g.tangent[(size_t)i * g.tangentComps], 12);
				tangents[(size_t)i * 4 + 3] = g.tangentComps == 4 ? g.tangent[(size_t)i * 4 + 3] : 1.0f;
			}
		}
		else if (!g.uv.empty()) { uvTangents(g, tris, normals, tangents); }
		Sub s;
		s.firstVertex = (int)(out.verts.size() / kVertexFloats);
		s.firstIndex = (int)out.indices.size();
		s.indexCount = (int)tris.size();
		s.material = sm.material;
		out.verts.resize(out.verts.size() + (size_t)g.count * kVertexFloats, 0.0f);
		for (uint32_t i = 0; i < g.count; i++)
		{
			float* v = &out.verts[((size_t)s.firstVertex + i) * kVertexFloats];
			memcpy(v, &g.pos[(size_t)i * 3], 12);
			memcpy(v + 3, &normals[(size_t)i * 3], 12);
			if (!g.uv.empty()) { memcpy(v + 6, &g.uv[(size_t)i * 2], 8); }
			const uint8_t white[4] = { 255, 255, 255, 255 };
			memcpy(v + 8, g.colour.empty() ? white : &g.colour[(size_t)i * 4], 4);
			memcpy(v + 9, &tangents[(size_t)i * 4], 16);
		}
		if (clip)	// the interior-mask hulls of other buildings (kenshi-k16.2.565): this submesh's own vertices and triangles, cut
		{
			std::vector<float> block(out.verts.begin() + (ptrdiff_t)s.firstVertex * kVertexFloats, out.verts.end());
			std::vector<uint32_t> local = tris;
			if (clipTriangles(*clip, kVertexFloats, block, local))
			{
				out.verts.resize((size_t)s.firstVertex * kVertexFloats);
				out.verts.insert(out.verts.end(), block.begin(), block.end());
				tris = std::move(local);
				s.indexCount = (int)tris.size();
				cut = true;
				if (clipLog()) { fprintf(stderr, "interior-clip: cut %s submesh %s: %zu triangles left\n", path.c_str(), sm.material.c_str(), tris.size() / 3); }
			}
			if (tris.empty()) { out.verts.resize((size_t)s.firstVertex * kVertexFloats); continue; }
		}
		out.hasColour = out.hasColour || !g.colour.empty();
		out.indices.insert(out.indices.end(), tris.begin(), tris.end());
		// render.open_windows: the submesh's small detached islands (a window barrier is a 2-triangle quad welded to nothing else)
		if (madeWall) {}	// no detached quads in a generated wall
		else if (openwindows::isPanePath(path)) { s.islands.push_back(openwindows::whole(out.verts, kVertexFloats, out.indices, (uint32_t)s.firstIndex, (uint32_t)s.indexCount)); }
		else { s.islands = openwindows::find(out.verts, kVertexFloats, out.indices, (uint32_t)s.firstIndex, (uint32_t)s.indexCount); }
		out.subs.push_back(s);
	}
	if (cut)	// the bounds follow what is left
	{
		for (int a = 0; a < 3; a++) { out.bmin[a] = 1e30f; out.bmax[a] = -1e30f; }
		for (const Sub& sb : out.subs)
		{
			for (int i = 0; i < sb.indexCount; i++)
			{
				const float* v = &out.verts[((size_t)sb.firstVertex + out.indices[(size_t)sb.firstIndex + i]) * kVertexFloats];
				for (int a = 0; a < 3; a++) { out.bmin[a] = std::min(out.bmin[a], v[a]); out.bmax[a] = std::max(out.bmax[a], v[a]); }
			}
		}
	}
	return !out.subs.empty();
}

// Median split on the longest centroid axis, leaves of up to 6 triangles; triangles reordered into leaf order.
void WorldBuildings::buildPick(PickMesh& out, const std::vector<float>& tris, const std::vector<uint8_t>& skip, const std::vector<float>& uvs, const std::vector<uint8_t>& sub)
{
	const size_t n = tris.size() / 9;
	out.tris.clear();
	out.skip.clear();
	out.uv.clear();
	out.sub.clear();
	out.nodes.clear();
	if (n == 0) { return; }
	std::vector<uint32_t> idx(n);
	for (size_t i = 0; i < n; i++) { idx[i] = (uint32_t)i; }
	std::vector<float> cen(n * 3);
	for (size_t i = 0; i < n; i++) { for (int a = 0; a < 3; a++) { cen[i * 3 + a] = (tris[i * 9 + a] + tris[i * 9 + 3 + a] + tris[i * 9 + 6 + a]) / 3; } }
	out.tris.reserve(tris.size());
	out.nodes.reserve(n / 3 + 1);
	struct Range { size_t node, lo, hi; };
	out.nodes.push_back({});
	std::vector<Range> stack{ { 0, 0, n } };
	// leaf order is assigned as ranges are finished: reorder idx in place by nth_element, then emit triangles at the end in idx order
	std::vector<PickNode>& nodes = out.nodes;
	while (!stack.empty())
	{
		const Range r = stack.back();
		stack.pop_back();
		float lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f }, clo[3] = { 1e30f, 1e30f, 1e30f }, chi[3] = { -1e30f, -1e30f, -1e30f };
		for (size_t k = r.lo; k < r.hi; k++)
		{
			const size_t t = idx[k];
			for (int c = 0; c < 3; c++) { for (int a = 0; a < 3; a++) { lo[a] = std::min(lo[a], tris[t * 9 + c * 3 + a]); hi[a] = std::max(hi[a], tris[t * 9 + c * 3 + a]); } }
			for (int a = 0; a < 3; a++) { clo[a] = std::min(clo[a], cen[t * 3 + a]); chi[a] = std::max(chi[a], cen[t * 3 + a]); }
		}
		PickNode nd = {};
		for (int a = 0; a < 3; a++) { nd.lo[a] = lo[a]; nd.hi[a] = hi[a]; }
		int axis = 0;
		for (int a = 1; a < 3; a++) { if (chi[a] - clo[a] > chi[axis] - clo[axis]) { axis = a; } }
		if (r.hi - r.lo <= 6 || chi[axis] - clo[axis] <= 0) { nd.a = (int32_t)r.lo; nd.b = 0; nd.count = (int32_t)(r.hi - r.lo); nodes[r.node] = nd; continue; }
		const size_t mid = (r.lo + r.hi) / 2;
		std::nth_element(idx.begin() + (ptrdiff_t)r.lo, idx.begin() + (ptrdiff_t)mid, idx.begin() + (ptrdiff_t)r.hi, [&](uint32_t p, uint32_t q) { return cen[p * 3 + axis] < cen[q * 3 + axis]; });
		nd.a = (int32_t)nodes.size();
		nodes.push_back({});
		nd.b = (int32_t)nodes.size();
		nodes.push_back({});
		nd.count = 0;
		nodes[r.node] = nd;
		stack.push_back({ (size_t)nd.a, r.lo, mid });
		stack.push_back({ (size_t)nd.b, mid, r.hi });
	}
	for (size_t k = 0; k < n; k++) { out.tris.insert(out.tris.end(), tris.begin() + (ptrdiff_t)idx[k] * 9, tris.begin() + (ptrdiff_t)idx[k] * 9 + 9); }
	out.skip.reserve(n);
	for (size_t k = 0; k < n; k++) { out.skip.push_back(skip[idx[k]]); }
	out.sub.reserve(n);
	for (size_t k = 0; k < n; k++) { out.sub.push_back(sub[idx[k]]); }
	out.uv.reserve(n * 6);
	for (size_t k = 0; k < n; k++) { out.uv.insert(out.uv.end(), uvs.begin() + (ptrdiff_t)idx[k] * 6, uvs.begin() + (ptrdiff_t)idx[k] * 6 + 6); }
}

void WorldBuildings::worker()
{
	for (;;)
	{
		Job job;
		bool bg = false;
		{
			std::unique_lock<std::mutex> lk(mu_);
			// a background job (the precache) is takeable only while fewer than kBgWorkers run: the other workers keep to the near and in-view jobs
			auto pick = [this] {
				auto best = jobs_.end();	// the lowest prio, the earliest of equals (a FIFO while nothing is ranked)
				for (auto it = jobs_.begin(); it != jobs_.end(); ++it)
				{
					if (it->prio >= rq::kBackgroundPrio && bgBusy_ >= kBgWorkers) { continue; }
					if (best == jobs_.end() || it->prio < best->prio) { best = it; }
				}
				return best;
			};
			auto best = jobs_.end();
			jobCv_.wait(lk, [&] { if (quit_) { return true; } best = pick(); return best != jobs_.end(); });
			if (quit_) { return; }
			bg = best->prio >= rq::kBackgroundPrio;
			if (bg) { bgBusy_++; }
			job = std::move(*best);
			jobs_.erase(best);
		}
		Result r;
		r.isMesh = job.isMesh;
		r.id = job.id;
		std::string err;
#ifdef KCLIENT_DEV_TOOLS
		coldEvict(job.path);
		{
			std::error_code ec;
			r.fileBytes = (size_t)std::filesystem::file_size(job.path, ec);
			if (ec) { r.fileBytes = 0; }
		}
		const auto decode0 = std::chrono::steady_clock::now();
#endif
		r.ok = job.isMesh ? decodeMesh(job.path, r.mesh, job.clip.get(), data_.madeWalls.get()) : dds_load(job.path, r.tex, err);
#ifdef KCLIENT_DEV_TOOLS
		r.decodeS = std::chrono::duration<double>(std::chrono::steady_clock::now() - decode0).count();
		const auto pick0 = std::chrono::steady_clock::now();
#endif
		if (r.ok && job.isMesh)	// the drawn triangles and their BVH, off the logic thread (kenshi-k16.2.382.2)
		{
			std::vector<float> tris;
			std::vector<uint8_t> skip;	// glass and effect submeshes are drawn but never picked (kenshi-k16.2.396.5)
			std::vector<float> uvs;	// per triangle, the three corners' texcoords: the alpha cut-out test (kenshi-sagp)
			std::vector<uint8_t> subOf;	// per triangle, its submesh (255: past the 254th)
			uint32_t subNo = 0;
			for (const Sub& sb : r.mesh.subs)
			{
				const std::string mat = lower(sb.material);
				const uint8_t sk = mat.find("glass") != std::string::npos || mat.find("effect") != std::string::npos || mat.find("particle") != std::string::npos || mat.find("decal") != std::string::npos;
				for (int i = 0; i + 2 < sb.indexCount; i += 3)
				{
					for (int c = 0; c < 3; c++)
					{
						const float* v = &r.mesh.verts[((size_t)sb.firstVertex + r.mesh.indices[(size_t)sb.firstIndex + i + c]) * kVertexFloats];
						tris.insert(tris.end(), v, v + 3);
						uvs.push_back(v[6]);
						uvs.push_back(v[7]);
					}
					skip.push_back(sk);
					subOf.push_back((uint8_t)std::min<uint32_t>(subNo, 255));
				}
				subNo++;
			}
			buildPick(r.mesh.pick, tris, skip, uvs, subOf);
		}
#ifdef KCLIENT_DEV_TOOLS
		r.pickS = std::chrono::duration<double>(std::chrono::steady_clock::now() - pick0).count();
#endif
		{
			std::lock_guard<std::mutex> lk(mu_);
			results_.push_back(std::move(r));
			if (bg) { bgBusy_--; }
		}
		resCv_.notify_all();
		if (bg) { jobCv_.notify_one(); }	// a background slot is free: a waiting worker may take the next
	}
}

// The logic half of a decoded mesh: the CPU fields (subs, bounds, the hull) here, the buffers in a render queue job that publishes them into m.gpu
// (RENDER_THREAD.md §7.2, kenshi-k16.2.205.12.35). Streaming: a stream-lane job, and the mesh is Uploading until promote() sees its Handle. Blocking:
// a frame-lane job, which runs before the packet being filled is drawn, so the mesh is Ready at once and this frame's pack may name it.
void WorldBuildings::uploadMesh(MeshEntry& m, MeshCpu& cpu, bool blocking)
{
	struct Data { std::vector<float> verts; std::vector<uint32_t> indices; };
	auto data = std::make_shared<Data>(Data{ std::move(cpu.verts), std::move(cpu.indices) });
	const size_t bytes = data->verts.size() * sizeof(float) + data->indices.size() * sizeof(uint32_t);
	m.gpu = rq::Handle<MeshGpu>();
	m.lane = blocking ? rq::Lane::kFrame : rq::Lane::kStream;
	rq::push("buildings.mesh", [this, data, h = m.gpu, path = m.path] {
#ifdef KCLIENT_DEV_TOOLS
		const auto create0 = std::chrono::steady_clock::now();
#endif
		MeshGpu g;
		sg_buffer_desc bd = {};
		bd.data = { data->verts.data(), data->verts.size() * sizeof(float) };
		bd.label = "building-verts";
		g.vbuf = sg_make_buffer(&bd);
		bd = {};
		bd.usage.vertex_buffer = false;
		bd.usage.index_buffer = true;
		bd.data = { data->indices.data(), data->indices.size() * sizeof(uint32_t) };
		bd.label = "building-indices";
		g.ibuf = sg_make_buffer(&bd);
		h.publish(g);
#ifdef KCLIENT_DEV_TOOLS
		{	// the create is timed on the render thread, where it runs (popin, kenshi-k16.2.258.2)
			const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - create0).count();
			std::lock_guard<std::mutex> lk(popin.mu);
			popin.meshes[path].create += s;
		}
#endif
	}, m.lane, bytes, m.prio);
	const std::vector<float>& verts = data->verts;
	const std::vector<uint32_t>& indices = data->indices;
	if (m.keepHull)
	{
		const size_t n = verts.size() / kVertexFloats;
		m.hullPos.resize(n * 3);
		for (size_t i = 0; i < n; i++) { for (int k = 0; k < 3; k++) { m.hullPos[i * 3 + k] = verts[i * kVertexFloats + k]; } }
		m.hullIdx.clear();
		for (const Sub& sb : cpu.subs) { for (int i = 0; i < sb.indexCount; i++) { m.hullIdx.push_back((uint32_t)(sb.firstVertex + indices[sb.firstIndex + i])); } }
	}
	// kenshi-k16.2.382.2: the drawn triangles and their BVH (built on the worker, buildPick) for the standing ray and the drawn picks; no query decodes a mesh
	// on the frame. Kept across an eviction (the entry is only read while the mesh is Ready).
	if (pickTris_.find(m.path) == pickTris_.end())
	{
		pickBytes_ += cpu.pick.bytes();
		pickTris_.emplace(m.path, std::move(cpu.pick));
		static size_t logged = 0;
		if (pickBytes_ >= logged + (8u << 20)) { logged = pickBytes_; evlog::add("pickmem", 0, 0, "drawn-triangle BVHs: %zu meshes, %.1f MB", pickTris_.size(), pickBytes_ / 1048576.0); }
	}
	m.subs = std::move(cpu.subs);
	m.indices = indices;
	m.hasColour = cpu.hasColour;
	for (int k = 0; k < 3; k++)
	{
		m.bmin[k] = cpu.bmin[k];
		m.bmax[k] = cpu.bmax[k];
		m.center[k] = (cpu.bmin[k] + cpu.bmax[k]) / 2;
	}
	m.radius = std::sqrt((m.bmax[0] - m.bmin[0]) * (m.bmax[0] - m.bmin[0]) + (m.bmax[1] - m.bmin[1]) * (m.bmax[1] - m.bmin[1])
		+ (m.bmax[2] - m.bmin[2]) * (m.bmax[2] - m.bmin[2])) / 2;
	m.state = blocking ? Ready : Uploading;
	holdMoved(m, !blocking && m.pinned && m.needFrame != frame_);	// the boxes and, blocking, Ready (bedRay's memo)
}

// A decoded texture: the image and its view in a job, as uploadMesh. A blocking create is Ready at once; if sokol refuses the image the draw binds
// the fallback (texView) and promote() marks it Failed on the next drain.
void WorldBuildings::uploadTexture(TexEntry& t, DdsImage&& tex, bool blocking)
{
	// render.open_windows: a luma thumbnail (<= 128 px) for the barrier quads' dark-patch test; a small mip, cheap to decode here
	{
		int level = 0;
		while (level + 1 < tex.mips && (std::max(tex.width, tex.height) >> level) > 128) { level++; }
		std::vector<uint8_t> rgba;
		int w = 0, h = 0;
		t.thumb.clear();
		t.alpha.clear();
		t.tw = t.th = 0;
		if (dds_decode(tex, level, rgba, w, h) && w > 0 && h > 0 && rgba.size() >= (size_t)w * h * 4)
		{
			// the alpha channel for the pick's cut-out test (kenshi-sagp), kept only when some texel is not opaque
			uint8_t amin = 255;
			for (size_t i = 0; i < (size_t)w * h; i++) { amin = std::min(amin, rgba[i * 4 + 3]); }
			if (amin < 255) { t.alpha.resize((size_t)w * h); for (size_t i = 0; i < t.alpha.size(); i++) { t.alpha[i] = rgba[i * 4 + 3]; } }
			t.thumb.resize((size_t)w * h);
			for (size_t i = 0; i < t.thumb.size(); i++) { const uint8_t* p = &rgba[i * 4]; t.thumb[i] = (uint8_t)(0.2126f * p[0] + 0.7152f * p[1] + 0.0722f * p[2]); }
			t.tw = w;
			t.th = h;
		}
	}
	auto data = std::make_shared<DdsImage>(std::move(tex));
	const size_t bytes = data->data.size();
	t.gpu = rq::Handle<TexGpu>();
	t.lane = blocking ? rq::Lane::kFrame : rq::Lane::kStream;
	auto finish = [h = t.gpu](sg_image img) {
		TexGpu g;
		if (sg_query_image_state(img) == SG_RESOURCESTATE_VALID)
		{
			sg_view_desc vd = {};
			vd.texture.image = img;
			g.img = img;
			g.view = sg_make_view(&vd);
		}
		else if (img.id != SG_INVALID_ID) { sg_destroy_image(img); }
		h.publish(g);
	};
	if (blocking)	// the frame lane runs every job before this packet's draw: one create (a split would buy nothing)
	{
		rq::push("buildings.texture", [this, file = t.file, data, finish] {
#ifdef KCLIENT_DEV_TOOLS
			const auto create0 = std::chrono::steady_clock::now();
#endif
			finish(dds_make_image(*data, "building-texture"));
#ifdef KCLIENT_DEV_TOOLS
			const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - create0).count();
			std::lock_guard<std::mutex> lk(popin.mu);
			popin.textures[file].create += s;
#endif
		}, t.lane, bytes, t.prio);
	} else {	// streamed: a large texture in slices over several drains (dds_queue_image, kenshi-k16.2.205.12.74); Ready once the last one ran
		dds_queue_image(data, "building-texture", dds_slice(), [this, file = t.file, prio = t.prio](size_t b, std::function<void()> job) {
#ifdef KCLIENT_DEV_TOOLS
			rq::push("buildings.texture", [this, file, job = std::move(job)] {
				const auto create0 = std::chrono::steady_clock::now();
				job();
				const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - create0).count();
				std::lock_guard<std::mutex> lk(popin.mu);
				popin.textures[file].create += s;
			}, rq::Lane::kStream, b, prio);
#else
			(void)file;
			rq::push("buildings.texture", std::move(job), rq::Lane::kStream, b, prio);
#endif
		}, finish);
	}
	t.state = blocking ? Ready : Uploading;
}

// The creates that have run: an Uploading entry whose Handle is ready becomes Ready (a texture sokol refused: Failed); a frame-lane texture is
// checked for the same refusal. Logic side, at drain's start.
void WorldBuildings::promote()
{
	size_t keep = 0;
	// A created mesh or texture of the background precache (pinned, no real need names it this frame) turns Ready only on every kHoldBatch-th frame
	// (kenshi-g3e5): each Ready bumps stateGen_ / holdGen_, which re-pack the draws, re-key the sim's ground ray, the pick boxes and the props' item
	// heights (SimView::thingY moves with the floor that loads), and one bump a frame through the whole precache made every frame 30 % dearer
	// (Hub: mean 12.9 -> 16.6 ms, props 0.06 -> 1.3 ms). A real need (needFrame == frame_) promotes at once. heldReady_ counts the created ones waiting.
	const bool batchFrame = frame_ % kHoldBatch == 0;
	heldReady_ = 0;
	for (size_t i = 0; i < uploading_.size(); i++)
	{
		const auto [isMesh, id] = uploading_[i];
		if (isMesh)
		{
			MeshEntry& m = meshes_[id];
			if (!m.gpu.ready()) { uploading_[keep++] = uploading_[i]; continue; }
			if (m.state == Uploading && m.pinned && m.needFrame != frame_ && !batchFrame) { uploading_[keep++] = uploading_[i]; heldReady_++; continue; }
			if (m.state == Uploading) { m.state = Ready; stateGen_++; holdGen_++; groundDirtyMesh((int)id); }
		} else {
			TexEntry& t = textures_[id];
			if (!t.gpu.ready()) { uploading_[keep++] = uploading_[i]; continue; }
			if (t.state == Uploading && t.pinned && t.needFrame != frame_ && !batchFrame && t.gpu.get().view.id != SG_INVALID_ID) { uploading_[keep++] = uploading_[i]; heldReady_++; continue; }
			const bool ok = t.gpu.get().view.id != SG_INVALID_ID;
			if (t.state == Uploading || !ok) { t.state = ok ? Ready : Failed; stateGen_++; }
			if (ok && t.lane == rq::Lane::kStream) { stats_.uploadedTextures++; }
		}
	}
	uploading_.resize(keep);
}

sg_view WorldBuildings::texView(int t, sg_view fallback) const
{
	if (t < 0 || textures_[t].state != Ready || !textures_[t].gpu.ready()) { return fallback; }
	const sg_view v = textures_[t].gpu.get().view;
	return v.id != SG_INVALID_ID ? v : fallback;
}

// Uploads finished decodes. wait: block until at least one is available (or nothing is outstanding).
void WorldBuildings::drain(bool wait, int maxItems)
{
	promote();
	int bgTaken = 0;
	for (int n = 0; maxItems < 0 || n < maxItems;)
	{
		Result r;
		{
			std::unique_lock<std::mutex> lk(mu_);
			if (wait && results_.empty()) { resCv_.wait(lk, [this] { return !results_.empty() || outstanding_ == 0; }); }
			if (results_.empty()) { return; }
			// a result of the background precache waits behind every other one, and at most kBgDrain of them a frame (kenshi-nbmu)
			auto it = results_.begin();
			if (preStarted_ && !wait) { while (it != results_.end() && resultIsBackground(*it)) { ++it; } }
			if (it == results_.end())
			{
				if (bgTaken >= kBgDrain) { return; }
				it = results_.begin();
				bgTaken++;
			}
			r = std::move(*it);
			results_.erase(it);
		}
		outstanding_--;
		n++;
		stateGen_++;	// a load state moved: the pack's what-loads list changed (kenshi-k16.2.205.11)
		if (r.isMesh)
		{
			MeshEntry& m = meshes_[r.id];
#ifdef KCLIENT_DEV_TOOLS
			if (popin.on)
			{
				PopIn::Mesh& a = popin.meshes[m.path];
				a.decode = r.decodeS; a.pick = r.pickS; a.fileBytes = r.fileBytes;
				a.cpuBytes = (r.mesh.verts.size() + r.mesh.indices.size()) * sizeof(float);
				a.tris = (int)(r.mesh.indices.size() / 3);
			}
#endif
			if (r.ok) { uploadMesh(m, r.mesh, wait); stats_.uploadedMeshes++; if (!wait) { uploading_.push_back({ true, r.id }); } }
			else { m.state = Failed; holdMoved(m, m.pinned && m.needFrame != frame_); }
		} else {
			TexEntry& t = textures_[r.id];
#ifdef KCLIENT_DEV_TOOLS
			if (popin.on)
			{
				PopIn::Tex& a = popin.textures[t.file];
				a.decode = r.decodeS; a.fileBytes = r.fileBytes;
				a.gpuBytes = r.tex.data.size();
				a.w = r.tex.width; a.h = r.tex.height; a.mips = r.tex.mips;
			}
#endif
			if (r.ok)
			{
				uploadTexture(t, std::move(r.tex), wait);
				uploading_.push_back({ false, r.id });
				if (wait) { stats_.uploadedTextures++; }	// streamed: counted once sokol took it (promote)
			}
			else { t.state = Failed; }
		}
	}
}

// ---- caches ----

int WorldBuildings::meshFor(const std::string& recordPath)
{
	const std::string file = recordPath.compare(0, 9, "madewall:") == 0 ? recordPath : res_->locate(recordPath);	// a made wall piece has no file
	if (file.empty()) { return -1; }
	auto [it, fresh] = meshIds_.emplace(file, (int)meshes_.size());
	if (fresh)
	{
		meshes_.emplace_back();
		meshes_.back().path = file;
	}
	return it->second;
}

int WorldBuildings::clippedMeshFor(const std::string& recordPath, uint32_t pid, std::shared_ptr<const MeshClip> clip)
{
	const std::string file = res_->locate(recordPath);
	if (file.empty()) { return -1; }
	meshes_.emplace_back();
	meshes_.back().file = file;
	meshes_.back().path = file + "#clip" + std::to_string(pid);	// its own key: pickTris_ and the logs are by path
	meshes_.back().clip = std::move(clip);
	return (int)meshes_.size() - 1;
}

// The hulls of a clipped part in its mesh frame. A world point w is m -> Pos + R (scale * stretch * (m + off)), so a plane n . w <= d becomes n' . m <= d' with
// n'_a = scale * stretch_a * (R^T n)_a and d' = d - n . Pos - n' . off.
std::shared_ptr<const MeshClip> WorldBuildings::clipOf(uint32_t pid) const
{
	const BuildingPartDef& def = data_.parts[pid];
	const BuildingInstance& b = data_.instances[def.clipInstance];
	double off[3];
	toMesh(offsetFrame, def.offset, off);
	auto out = std::make_shared<MeshClip>();
	for (const uint32_t h : data_.clipSets[(size_t)def.clipSet])
	{
		std::vector<std::array<float, 4>> planes;
		for (const std::array<float, 4>& pl : data_.clipHulls[h])
		{
			const double n[3] = { pl[0], pl[1], pl[2] };
			const float conj[4] = { b.qw, -b.qx, -b.qy, -b.qz };
			double r[3];
			rotate(conj, n, r);
			double q[3], d = pl[3] - (n[0] * b.x + n[1] * b.y + n[2] * b.z);
			for (int a = 0; a < 3; a++) { q[a] = (double)b.scale * b.stretch[a] * r[a]; d -= q[a] * off[a]; }
			planes.push_back({ (float)q[0], (float)q[1], (float)q[2], (float)d });
		}
		out->hulls.push_back(std::move(planes));
	}
	return out;
}

int WorldBuildings::textureFor(const std::string& file)
{
	auto [it, fresh] = texIds_.emplace(file, (int)textures_.size());
	if (fresh)
	{
		textures_.emplace_back();
		textures_.back().file = file;
	}
	return it->second;
}

// The texture rule (unconfirmed, see docs/reference/BUILDING_MATERIALS.md): a submesh whose Ogre material has a real script texture
// keeps it; everything else (StaticObject and friends) gets the part's MATERIAL_SPEC `texture map`; else grey (empty string).
std::string WorldBuildings::textureFile(const BuildingPartDef& def, const std::string& submeshMaterial, bool* scriptTexture, bool missingAsBlack) const
{
	if (scriptTexture) { *scriptTexture = false; }
	if (def.madeWall) { return submeshMaterial.empty() ? std::string() : res_->locate(submeshMaterial); }	// the art's submesh material is its texture file (madewall::Store::decode)
	// A feature record names its texture itself; a missing one keeps the no-albedo answer (rwh.160 measured the part-material path only, and
	// 92 placed feature instances of 8 FOLIAGE_MESH / MAP_FEATURES records would turn black on that guess; see recordTexture).
	if (def.featureMode >= 0 && !def.texture.empty()) { return res_->locate(def.texture); }
	if (lower(submeshMaterial) != "staticobject")
	{
		const std::string script = mats_->diffuse(submeshMaterial);
		if (!MaterialLib::placeholder(script)) { if (const std::string f = res_->find(script); !f.empty()) { if (scriptTexture) { *scriptTexture = true; } return f; } }
	}
	return recordTexture(def.texture, missingAsBlack);
}

// A BUILDING_PART's MATERIAL_SPEC `texture map` -> the file to bind. A name the install lacks binds the engine's default
// `black.dds` (16x16 RGBA 0), which is what the original does when a material names a texture the install does not ship (kenshi-rwh.160: the
// Black Desert City dome door's `Door_RESKIN_Texture.dds` is absent and the original's leaf binds black.dds - a dark plate, HDR luma 0.052, not
// the near-white plate a white/grey substitute draws). No name at all keeps "" (the material rule's grey): BUILDING_MATERIALS.md's 138
// MATERIAL_SPECs all set `texture map`, so that case is a part with no material record, which the original would fill from the BUILDING's or
// the town's material - no binding is recorded there, and rwh.160 measured none.
std::string WorldBuildings::recordTexture(const std::string& recordPath, bool missingAsBlack) const
{
	if (recordPath.empty()) { return ""; }
	const std::string f = res_->locate(recordPath);
	if (!f.empty() || !missingAsBlack) { return f; }
	return res_->locate("data/materials/black.dds");
}

void WorldBuildings::ensurePart(uint32_t pid)
{
	PartRt& rt = partRt_[pid];
	const BuildingPartDef& def = data_.parts[pid];
	if (rt.mesh == -2)
	{
		rt.mesh = def.marker && hideMarkers ? -1 : def.clipSet >= 0 ? clippedMeshFor(def.mesh, pid, clipOf(pid)) : meshFor(def.mesh);
		if (rt.mesh >= 0)
		{
			if (meshParts_.size() < meshes_.size()) { meshParts_.resize(meshes_.size()); }
			meshParts_[rt.mesh].push_back(pid);
			holdMoved(rt.mesh, forcePrio_ >= 0);
		} else { holdGen_++; }	// the part has its mesh (instanceHolds reads it: bedRay's memo)
	}
	if (rt.mesh < 0) { return; }
	MeshEntry& m = meshes_[rt.mesh];
	m.lastUsed = frame_;
	if (forcePrio_ < 0 && m.holdPending) { m.holdPending = false; holdGen_++; groundDirtyMesh(rt.mesh); }
	if (forcePrio_ >= 0) { m.pinned = true; m.pscore = std::min(m.pscore, forcePrio_); }
	noteScore(m.score, m.scoreFrame, *m.prio, partPrio(pid));
	if (forcePrio_ < 0) { m.needFrame = frame_; }
	if (def.kind == 2 || def.stairs || def.stairMate) { m.keepHull = true; }	// the mask hull (insideInterior) and a staircase (the floor hotspot reads its treads)
	if (m.state == Unloaded)
	{
		m.state = Loading;
		holdMoved(m, forcePrio_ >= 0);	// every mesh state move bumps it (bedRay's memo, kenshi-k16.2.205.12.111)
		queue(true, rt.mesh, m.file.empty() ? m.path : m.file, partPrio(pid), m.clip);
	}
	if (m.state == Failed) { rt.openDone = true; return; }	// nothing to classify (and the bake's render.open_windows gate must not wait for it)
	if (m.state != Ready) { return; }
	if (def.kind == 2) { rt.resolved = true; resolveOpenWindows(pid); return; }	// interior mask: bounds only
	if (!rt.resolved)
	{
		rt.subTex.assign(m.subs.size(), -1);
		rt.subFlat.assign(m.subs.size(), 0);
		const std::string own = def.texture.empty() ? "" : res_->locate(def.texture);
		for (size_t i = 0; i < m.subs.size(); i++)
		{
			bool script = false;
			const std::string f = textureFile(def, m.subs[i].material, &script);
			if (!f.empty()) { rt.subTex[i] = textureFor(f); }
			rt.subFlat[i] = script;	// a script material's own texture: the part's normal map is not its, and no per-mesh script names a normal unit (k16.2.23)
		}
		auto extra = [&](const std::string& rec) { const std::string f = rec.empty() ? "" : res_->locate(rec); return f.empty() ? -1 : textureFor(f); };
		rt.normalTex = extra(def.normal);
		rt.tex2Tex = m.hasColour ? extra(def.texture2) : -1;	// DUAL needs vertex alpha
		rt.nrm2Tex = m.hasColour ? extra(def.normal2) : -1;
		rt.maskTex = def.limb ? extra(def.colorMap) : -1;	// a severed limb's body mask (skin tone mask), otherwise none
		rt.ownTex = def.limb && !own.empty() ? textureFor(own) : -1;	// the limb's own `texture map`; SeveredLimbItem ignores the submesh's script material
		rt.resolved = true;
	}
	std::vector<int> wanted = rt.subTex;
	wanted.push_back(rt.normalTex);
	wanted.push_back(rt.tex2Tex);
	wanted.push_back(rt.nrm2Tex);
	wanted.push_back(rt.maskTex);
	wanted.push_back(rt.ownTex);
	for (const int t : wanted)
	{
		if (t < 0) { continue; }
		TexEntry& te = textures_[t];
		te.lastUsed = frame_;
		if (forcePrio_ >= 0) { te.pinned = true; te.pscore = std::min(te.pscore, forcePrio_); }
		noteScore(te.score, te.scoreFrame, *te.prio, partPrio(pid));
		if (forcePrio_ < 0) { te.needFrame = frame_; }
		if (te.state == Unloaded)
		{
			te.state = Loading;
			queue(false, t, te.file, partPrio(pid));
		}
	}
	if (forcePrio_ >= 0) { return; }	// the precache only loads: the window classification (a frame-lane index buffer) waits for the part's first real need
	resolveOpenWindows(pid);
}

// render.open_windows: classify the part's small detached islands (one finding per candidate: the islands are geometric, the verdict texture) and
// build its patched index buffer. A barrier island samples a dark patch of the part's own atlas (openwindows::dark), so it needs the albedo's luma
// thumbnail; until every submesh texture is ready (or failed) this waits for the next frame. The sub ranges are unchanged (barrier triangles become
// degenerate), so every draw site keeps using them; the extra buffer is only made for a part that has a barrier.
void WorldBuildings::resolveOpenWindows(uint32_t pid)
{
	PartRt& rt = partRt_[pid];
	const BuildingPartDef& def = data_.parts[pid];
	if (rt.openDone) { return; }
	// The cavity lining behind the windows (a black wall: a `black`-named shell part, kind 0, or a black interior part, kind 1) would shut the light out
	// again once the barrier quads are gone, so the draw and the shadow pass leave it out of a building whose windows this opens (the bake already
	// skips every blackCap part). It is only ever hidden together with an opened barrier of its own building (the visibility loop's anyOpen).
	{
		std::string lowered = def.mesh;
		for (char& c : lowered) { c = (char)tolower((unsigned char)c); }
		rt.openHide = (def.kind == 0 || def.kind == 1) && lowered.find("black") != std::string::npos;
	}
	if (rt.mesh < 0) { rt.openDone = true; return; }	// no mesh (a hidden position marker, a missing file): nothing to classify
	if (!rt.resolved) { return; }
	if (def.kind != 0 && def.kind != 1) { rt.openDone = true; return; }	// shell and interior parts; not furniture, features, props, masks
	if (def.blackCap || def.marker || def.materialType != 0) { rt.openDone = true; return; }	// the cut caps, position markers, glass / foliage
	const MeshEntry& m = meshes_[rt.mesh];
	if (m.state != Ready || m.indices.empty()) { return; }
	std::vector<uint32_t> drop;
	for (size_t si = 0; si < m.subs.size() && si < rt.subTex.size(); si++)
	{
		const std::vector<openwindows::Island>& islands = m.subs[si].islands;
		if (islands.empty()) { continue; }
		const int t = rt.subTex[si];
		if (t < 0) { continue; }
		const TexEntry& te = textures_[t];
		if (te.state == Unloaded || te.state == Loading) { return; }	// wait for the atlas; a failed one simply has no barriers
		if (te.state != Ready || te.thumb.empty()) { continue; }
		const openwindows::Texel tex = { te.thumb.data(), nullptr, te.tw, te.th };
		// the islands' triangle numbers are submesh-local; the patch below writes the mesh's whole index list
		const uint32_t base = (uint32_t)(m.subs[si].firstIndex / 3);
		for (const uint32_t tri : openwindows::triangles(islands, def.tileX, def.tileY, tex)) { drop.push_back(base + tri); }
	}
	if (!drop.empty())
	{
		std::vector<uint32_t> patched = m.indices;
		for (const uint32_t tri : drop)
		{
			const size_t at = (size_t)tri * 3;
			if (at + 2 >= patched.size()) { continue; }
			const uint32_t v = patched[at];
			patched[at] = patched[at + 1] = patched[at + 2] = v;
		}
		auto list = std::make_shared<std::vector<uint32_t>>(std::move(patched));
		const size_t bytes = list->size() * sizeof(uint32_t);
		rt.openIbuf = rq::Handle<sg_buffer>();
		rq::push("buildings.open-indices", [list, h = rt.openIbuf] {
			sg_buffer_desc bd = {};
			bd.usage.index_buffer = true;
			bd.data = { list->data(), list->size() * sizeof(uint32_t) };
			bd.label = "building-indices-open";
			h.publish(sg_make_buffer(&bd));
		}, rq::Lane::kFrame, bytes);
		rt.openHas = true;
	}
	rt.openDone = true;
}

void WorldBuildings::evict()
{
	size_t ready = 0;
	for (const MeshEntry& m : meshes_) { ready += m.state == Ready; }
	if (ready > kMaxMeshes)
	{
		for (size_t i = 0; i < meshes_.size(); i++)
		{
			MeshEntry& m = meshes_[i];
			if (m.state != Ready || m.lastUsed + 120 > frame_ || m.pinned) { continue; }
			stateGen_++;
			groundDirtyMesh((int)i);	// before the state moves: the box of the Ready mesh is the region the eviction changes
			// in its create's lane, behind the create; the lanes run a job only on the draw of the packet it was queued for or a later one, so a
			// packet that still names the mesh (drawn again: §7.1 rule 4) is never drawn after the destroy (renderqueue.hpp)
			rq::push("buildings.mesh-free", [h = m.gpu] { sg_destroy_buffer(h.get().vbuf); sg_destroy_buffer(h.get().ibuf); }, m.lane);
			m.gpu = rq::Handle<MeshGpu>();
			m.state = Unloaded;
			holdGen_++;
			m.hullPos.clear();
			m.hullIdx.clear();
			if (const auto pk = pickTris_.find(m.path); pk != pickTris_.end()) { pickBytes_ -= pk->second.bytes(); pickTris_.erase(pk); }	// rebuilt by the reload's worker (kenshi-k16.2.382.2: bounded with the Ready meshes)
			for (PartRt& rt : partRt_) { if (rt.mesh == (int)i) { rt.resolved = false; } }
		}
	}
	ready = 0;
	for (const TexEntry& t : textures_) { ready += t.state == Ready; }
	if (ready > kMaxTextures)
	{
		for (size_t i = 0; i < textures_.size(); i++)
		{
			TexEntry& t = textures_[i];
			if (t.state != Ready || t.lastUsed + 120 > frame_ || t.pinned) { continue; }
			stateGen_++;
			rq::push("buildings.texture-free", [h = t.gpu] { sg_destroy_view(h.get().view); sg_destroy_image(h.get().img); }, t.lane);
			t.gpu = rq::Handle<TexGpu>();
			t.state = Unloaded;
		}
	}
}

// ---- the background world precache (kenshi-nbmu) ----

namespace
{
const cfg::Text kPrecache{ cfg::Group{ "Performance" }, "stream.precache", "off", { "off", "high" },
	"Background world precache (kenshi-nbmu): high = once the load screen lifts, every static building in the world (shells, interiors, furniture, features and the parts nested under a building: meshes and textures) is decoded on loader threads and uploaded in what the near and in-view streams leave (stream.precache_ms a frame), so a far town shows no black stand-in; it holds a few GB of RAM and VRAM (see dump precache) and is never evicted. Nothing is delayed for it: the load screen, the sim and the near streams go first. off: buildings stream in as the camera reaches them" };

// the resident set in bytes; 0 where there is no probe (only Linux has one: /proc/self/statm), which the reports print as "RSS n/a"
size_t residentBytes()
{
#if defined(__linux__)
	FILE* f = fopen("/proc/self/statm", "r");
	if (!f) { return 0; }
	unsigned long pages = 0, res = 0;
	const int n = fscanf(f, "%lu %lu", &pages, &res);
	fclose(f);
	return n == 2 ? (size_t)res * (size_t)sysconf(_SC_PAGESIZE) : 0;
#else
	return 0;
#endif
}

// "RSS +123 MB" for a delta, or "RSS n/a" when either end has no probe
std::string rssDeltaText(size_t now, size_t base)
{
	if (now == 0 || base == 0) { return "RSS n/a"; }
	char b[48];
	snprintf(b, sizeof b, "RSS %+.0f MB", ((double)now - (double)base) / 1048576.0);
	return b;
}

double wallNow() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
}

bool WorldBuildings::resultIsBackground(const Result& r) const
{
	const bool pin = r.isMesh ? meshes_[r.id].pinned : textures_[r.id].pinned;
	const uint64_t f = r.isMesh ? meshes_[r.id].scoreFrame : textures_[r.id].scoreFrame;
	return pin && f != frame_;
}

void WorldBuildings::precacheStop()
{
	for (MeshEntry& m : meshes_) { m.pinned = false; m.pscore = 1e30f; }
	for (TexEntry& t : textures_) { t.pinned = false; t.pscore = 1e30f; }
	preLive_.clear();
	preStarted_ = false;
	preDone_ = false;
}

// Once a frame from update(), after the frame's own needs were queued: stream.precache=high starts at the first streaming frame (the load screen
// is down), queues every static building's shell parts nearest the camera first, and keeps at most kPrecacheWindow jobs in flight so the decoded
// data does not pile up in RAM ahead of the uploads.
void WorldBuildings::precacheStep(const double cam[3])
{
	static uint64_t seen = ~0ull;
	if (const uint64_t g = cfg::generation(); g != seen) { seen = g; preHigh_ = kPrecache.get() == "high"; }
	if (!preHigh_)
	{
		if (preStarted_) { precacheStop(); }
		static bool liftLogged = false;
		if (!liftLogged) { liftLogged = true; fprintf(stderr, "kclient: precache: off, first streaming frame t=%.3f\n", wallNow()); }	// the off run's lift, the same clock as the pace file's rows (kenshi-rild)
		return;
	}
	if (!preStarted_)
	{
		preStarted_ = true;
		preDone_ = false;
		preT0_ = wallNow();
		preTDone_ = -1;
		preLastLog_ = preT0_;
		preRss0_ = residentBytes();
		preBytes0_ = rq::stats().streamBytes;
		std::vector<float> score(data_.parts.size(), 1e30f);
		for (size_t i = 0; i < staticCount_ && i < data_.instances.size(); i++)
		{
			const BuildingInstance& b = data_.instances[i];
			if (b.prop) { continue; }	// a sim item drawn as an instance is dynamic; every static building, its interiors, furniture and features count
			const double dx = b.x - cam[0], dy = b.y - cam[1], dz = b.z - cam[2];
			const float d = (float)std::min(std::sqrt(dx * dx + dy * dy + dz * dz), 9e5);
			for (uint32_t k = 0; k < b.partCount; k++)
			{
				const uint32_t pid = data_.partRefs[b.firstPart + k];
				if (data_.parts[pid].marker) { continue; }	// every kind: shell, interior, mask, furniture, feature
				score[pid] = std::min(score[pid], kPrecacheBase + d);
			}
		}
		preLive_.clear();
		for (uint32_t pid = 0; pid < score.size(); pid++) { if (score[pid] < 1e29f) { preLive_.push_back(pid); } }
		std::sort(preLive_.begin(), preLive_.end(), [&](uint32_t a, uint32_t b) { return score[a] < score[b]; });
		preScore_ = std::move(score);
		preTotalParts_ = preLive_.size();
		fprintf(stderr, "kclient: precache: start t=%.3f, %zu parts of the world's buildings\n", preT0_, preTotalParts_);
	}
	if (preDone_) { return; }
	size_t inflight;
	{
		std::lock_guard<std::mutex> lk(mu_);
		inflight = jobs_.size() + results_.size() + uploading_.size() - heldReady_;	// a created one waiting for its batch holds no RAM
	}
	size_t keep = 0;
	for (size_t i = 0; i < preLive_.size(); i++)
	{
		const uint32_t pid = preLive_[i];
		const PartRt& rt = partRt_[pid];
		// past the window only the parts already begun are looked at again (their next texture); a fresh part's first ensure queues its mesh
		if (inflight >= kPrecacheWindow && rt.mesh == -2) { for (; i < preLive_.size(); i++) { preLive_[keep++] = preLive_[i]; } break; }
		forcePrio_ = preScore_[pid];
		ensurePart(pid);
		forcePrio_ = -1;
		bool done = rt.mesh == -1;
		if (rt.mesh >= 0)
		{
			const MeshEntry& m = meshes_[rt.mesh];
			if (m.state == Failed) { done = true; }
			else if (m.state == Ready && rt.resolved)
			{
				done = true;
				auto pending = [&](int t) { if (t >= 0 && textures_[t].state != Ready && textures_[t].state != Failed) { done = false; } };
				for (const int t : rt.subTex) { pending(t); }
				pending(rt.normalTex); pending(rt.tex2Tex); pending(rt.nrm2Tex);
			}
			if (!done) { inflight++; }
		}
		if (!done) { preLive_[keep++] = pid; }
	}
	preLive_.resize(keep);
	const double now = wallNow();
	if (preLive_.empty())
	{
		preDone_ = true;
		preTDone_ = now - preT0_;
		preRssDone_ = residentBytes();
		preBytesDone_ = rq::stats().streamBytes;
		fprintf(stderr, "kclient: precache: done t=%.3f in %.2f s since the lift; GPU creates %.0f MB, %s\n", preT0_ + preTDone_, preTDone_,
			(double)(preBytesDone_ - preBytes0_) / 1048576.0, rssDeltaText(preRssDone_, preRss0_).c_str());
	}
	else if (now - preLastLog_ >= 2.0)
	{
		preLastLog_ = now;
		fprintf(stderr, "kclient: precache: %zu of %zu parts left, %.1f s since the lift\n", preLive_.size(), preTotalParts_, now - preT0_);
	}
}

#ifdef KCLIENT_DEV_TOOLS
std::string WorldBuildings::precacheReport() const
{
	size_t pm = 0, pmReady = 0, pt = 0, ptReady = 0;
	for (const MeshEntry& m : meshes_) { if (m.pinned) { pm++; pmReady += m.state == Ready; } }
	for (const TexEntry& t : textures_) { if (t.pinned) { pt++; ptReady += t.state == Ready; } }
	char line[512];
	const double since = preStarted_ ? (preDone_ ? preTDone_ : wallNow() - preT0_) : 0.0;
	snprintf(line, sizeof line, "precache: %s, %zu of %zu parts left, %.2f s since the lift%s; pinned meshes %zu/%zu ready, textures %zu/%zu ready; GPU creates %.0f MB, %s\n",
		!preHigh_ ? "off" : !preStarted_ ? "waiting for the lift" : preDone_ ? "done" : "running", preLive_.size(), preTotalParts_, since, preDone_ ? " (done)" : "",
		pmReady, pm, ptReady, pt, preStarted_ ? (double)((preDone_ ? preBytesDone_ : rq::stats().streamBytes) - preBytes0_) / 1048576.0 : 0.0,
		preStarted_ ? rssDeltaText(preDone_ ? preRssDone_ : residentBytes(), preRss0_).c_str() : "RSS +0 MB");
	// the parts the precache covers, by kind (0 shell, 1 interior, 2 mask, 3 furniture, other): how many, and how many of them have their mesh ready
	size_t cnt[5] = {}, rdy[5] = {};
	for (uint32_t pid = 0; pid < preScore_.size(); pid++)
	{
		if (preScore_[pid] >= 1e29f) { continue; }
		const size_t k = (size_t)std::clamp(data_.parts[pid].kind, 0, 4);
		cnt[k]++;
		const int mi = partRt_[pid].mesh;
		rdy[k] += mi == -1 || (mi >= 0 && meshes_[mi].state == Ready);
	}
	char kl[256];
	snprintf(kl, sizeof kl, "precache kinds (parts ready/total): shell %zu/%zu, interior %zu/%zu, mask %zu/%zu, furniture %zu/%zu, other %zu/%zu\n",
		rdy[0], cnt[0], rdy[1], cnt[1], rdy[2], cnt[2], rdy[3], cnt[3], rdy[4], cnt[4]);
	char ml[160];
	const size_t rssNow = residentBytes();
	char rssText[32] = "RSS n/a";
	if (rssNow) { snprintf(rssText, sizeof rssText, "RSS %.0f MB", (double)rssNow / 1048576.0); }
	snprintf(ml, sizeof ml, "precache memory (any setting): %s, stream-lane GPU creates since start %.0f MB\n", rssText,
		(double)rq::stats().streamBytes / 1048576.0);
	return std::string(line) + kl + ml;
}
#endif

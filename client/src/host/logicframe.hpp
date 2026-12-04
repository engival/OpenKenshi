#pragma once

// The host's logic frame: the door poses, the world path's logic (logic_paths), logic_frame and the logic thread's start
// (kenshi-k16.2.369.9; the slice plan on kenshi-k16.2.369.2). The App state is host/app.hpp's.

#include <cstdint>
#include <string>
#include <vector>

#include "app/config.hpp"
#include "input/inputqueue.hpp"
#include "render/arrows.hpp"
#include "render/camera.hpp"
#include "frame/renderframe.hpp"

namespace host
{

// Defined in main.cpp, used by the logic frame
extern FramePacket gPackets[2];
extern const double kDoorMatch;
extern const double kScriptDt;
extern const double kStallMs;
extern const int kLoadsPerFrame;
extern const float kCreatorNear, kCreatorFar;
extern const cfg::Float kDustMotes;
extern const cfg::Bool kEyeAdapt;
extern const cfg::Int kFpsCap;
extern const cfg::Float kInteriorLight;
extern const cfg::Bool kInteriorMask;
extern const cfg::Float kLampBeams;
extern const cfg::Bool kLampOcclusion;
extern const cfg::Bool kLightProbes;
extern const cfg::Float kNavBand;
extern const cfg::Bool kNavOverlay;
extern const cfg::Bool kNavPruned;
extern const cfg::Float kNavStair;
extern const cfg::Bool kOccluderFade;
extern const cfg::Bool kOccluderGhost;
extern const cfg::Bool kShadowCache;
extern const cfg::Float kShadowSoft;
extern const cfg::Int kShadowStaticBudget;
extern const cfg::Float kStreamMs, kPrecacheMs;
extern const cfg::Int kVengeBeamsMax;
extern const cfg::Bool kVengeBeamsGate;
extern const cfg::Bool kStreamPriority, kLoadGate;
extern const cfg::Float kLoadStreamMs;
extern const cfg::Bool kStreamScripted;
extern const cfg::Int kStreamSliceMb;
extern const cfg::Float kSunBounce;
extern const cfg::Int kSunShaftsDebug;
extern const cfg::Float kSunShafts;
void camera_restore_frame();
Camera current_camera(float nearZ, float farZ);
void draw_hud();
void frame_await_target(FramePacket& pk, double dt);
void frame_loading(FramePacket& pk);
void frame_title(FramePacket& pk, double dt);
void hover_cursor();
// debug.route_preview (dev/routepreview.cpp; no-ops without KCLIENT_DEV_TOOLS): once a frame after the hover pick; a move_to click sent; its route answered
void route_preview_frame();
void route_preview_order(const double goal[3], uint32_t seq);
void route_preview_arrived(uint32_t seq);
// The road editor (dev/roadedit.cpp, kenshi-ix9r; no-ops without KCLIENT_DEV_TOOLS): fly the free camera to the next / previous suspect marker; the `roads dump` line
void roads_step(int dir);
void roads_frame();	// `roads frame`: the free camera onto the selected marker (kenshi-wsm5)
void roads_select_suspect(int index);	// the roads panel's row: fly to and select that suspect (kenshi-tqtd)
bool roads_pointer_to(int road, int marker);	// the script's `roads point`: the pointer onto that marker's handle, false when off screen
std::string roads_dump();
std::string roads_list();	// `roads list`: every suspect with its kind
std::string roads_counts();	// `roads counts`: the suspect counts raw / normalized and what normalization merged, shared and split (kenshi-yd3e)
void live_profile();
void live_squads();
void loading_shot();
void pick_mask_update();
bool place_session_camera();
void poll_local_server();
void resize_burst_frame();
void run_script(bool post);
void screenshot_world_frame();
void shot_pending_frame();
double sim_time();
void sky_ramp(double dt);
std::vector<Arrows::Mark> stealth_arrow_marks();
void take_weathers();
void update_camera(double dt);
void update_peek(double dt);
void update_session_load(double dt);
void update_ui(double dt);
void camera_basis(double f[3], double r[3], double u[3]);
RenderState& render_state();

// Defined in logicframe.cpp
void update_doors(double dt);
void logic_frame(FramePacket& pk);
void start_logic_thread();

}

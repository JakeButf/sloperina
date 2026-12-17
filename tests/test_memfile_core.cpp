// Host tests for the memfile save and load phases.
// Guest memory is host memory here: GameDataMgr, its type tables and save descriptor, WorldMgr,
// the player camera and the scene's components are host buffers registered as mapped regions, laid
// out as the game lays them out; the game's functions are host functions at main-relative offsets.
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "app/ui/builder.hpp"
#include "core/hash.hpp"
#include "fakes/fake_fs.hpp"
#include "fakes/fake_svc.hpp"
#include "features/saves/memfile.hpp"
#include "features/saves/memfile_actors.hpp"
#include "features/scene/warp.hpp"
#include "game/builds.hpp"
#include "game/env.hpp"
#include "game/gamedata.hpp"
#include "game/generated/memfilefields.h"
#include "game/patch_abi.hpp"
#include "game/phive.hpp"
#include "platform/memory.hpp"
#include "render/ui_frame.hpp"

using namespace gz;
using namespace gz::features;

namespace {

class HostMemory final : public platform::IMemory {
 public:
  void add(const void* p, usize n, bool write = true) { regions_.push_back({reinterpret_cast<uptr>(p), n, write}); }
  void clear() { regions_.clear(); }
  void begin_frame() noexcept override {}
  bool is_mapped(uptr addr, usize size, platform::MemPerms perm) noexcept override {
    return find(addr, size, (perm.raw() & static_cast<u32>(platform::MemPerm::Write)) != 0);
  }
  Result<void, platform::MemError> read_bytes(uptr addr, std::span<u8> out) noexcept override {
    if (!find(addr, out.size(), false))
      return Err(platform::MemError::Unmapped);
    std::memcpy(out.data(), reinterpret_cast<const void*>(addr), out.size());
    return {};
  }
  Result<void, platform::MemError> write_bytes(uptr addr, std::span<const u8> in) noexcept override {
    if (!find(addr, in.size(), true))
      return Err(platform::MemError::Unmapped);
    std::memcpy(reinterpret_cast<void*>(addr), in.data(), in.size());
    return {};
  }

 private:
  struct Region {
    uptr base;
    usize size;
    bool write;
  };
  bool find(uptr addr, usize size, bool write) const noexcept {
    if (addr < 0x1000u || addr + size < addr)
      return false;
    for (const auto& r : regions_)
      if (addr >= r.base && addr + size <= r.base + r.size && (!write || r.write))
        return true;
    return false;
  }
  std::vector<Region> regions_;
};

// The phases, in MemfileFeature::Phase's order.
enum Ph : u8 {
  kIdle, kSavingReq, kSavingWait, kCancelEvent, kFastWaitGd, kFastMovePre, kFastWaitReset,
  kWaitLoading, kFullWaitGd, kWaitArrival, kWaitSettle, kMoving, kActors, kHeld, kCamera,
};

// --- the game's field hashes ---------------------------------------------------------------------

constexpr u32 F_IS_LOADING_BANC = 0xEF2B60C2u;
constexpr u32 F_IS_CHILDHOOD = 0xCEA220D3u;
constexpr u32 F_MAGIC = 0x76B18200u;
constexpr u32 F_REQ_RESET_GIMMICK = 0x3FC35576u;
constexpr u32 F_RESET_GIMMICK_OPT = 0x37B1DAC9u;
constexpr u32 F_ALREADY_RESET_LOAD = 0x8CD71F3Au;
constexpr u32 F_SET_CHILD_MANUALLY = 0x86724737u;
constexpr u32 F_OVERRIDE_TRAVERSE = 0x7325CE62u;
constexpr u32 F_OVERRIDE_TRAVERSE_POS = 0x527FA715u;
constexpr u32 F_IS_GAME_OVER = 0x2FD0BC6Cu;
constexpr u32 F_IS_PAUSE = "Sequence_IsPause"_mmh3;
constexpr u32 GD_STR_MAP = "Sequence_CurrentBanc"_mmh3;
constexpr u32 GD_STR_SPAWN = 0x0B570AB2u;    // Sequence_ReservedNextStartPosName
constexpr u32 GD_STR_EVENT = 0xA242CCC2u;
constexpr u32 GD_STR_STARTER = 0x3AD1FD51u;
constexpr u32 GD_STR_NEXT_MAP = 0xEE27BF71u;
constexpr u32 GD_UINT_KNOWN = 0x3F8D9D86u;
constexpr u32 GD_VEC3_KNOWN = 0x8773F02Du;

// GameDataMgr's save descriptor.
constexpr u32 GD_MGR_FILE_COUNT = 0xCC0, GD_MGR_FILES_PTR = 0xCC8, GD_MGR_ACTIVE_SAVES = 0xD0C, GD_MGR_SYNC_BUSY = 0xD10;
constexpr u32 GD_DESC_BUF_SIZE = 0x50, GD_DESC_WRITTEN = 0x58, GD_DESC_SAVE_BUF = 0x60, GD_DESC_LOAD_BUF = 0x68;
constexpr u32 GD_DESC_FLAGS = 0x78, GD_DESC_LOAD_OK = 0x7A;
constexpr u8 GD_FLAG_SAVE_REQ = 1, GD_FLAG_LOAD_REQ = 2, GD_FLAG_SAVE_WORK = 4;
constexpr u32 GD_FIELD_SAVE_FILE = 0x10;
constexpr u32 GD_UINT_TYPE = 0x788, GD_UINT_STRIDE = 0x28, GD_UINT_VALUE = 0x1C;

constexpr i32 SAVE_WAIT_TIMEOUT = 180, LOAD_START_TIMEOUT = 10 * 60, QUIET_FRAMES = 3;
constexpr i32 CAMERA_WRITE_FRAMES = 10, CAMERA_GUARD = 4 * 60;
constexpr u32 CAMERA_STATE = 0x5B8, CAMERA_TURN_OFF = 0x7F0, CAMERA_TURN_BYTES = 0x60;
constexpr std::array<std::array<u32, 2>, 3> kActionRanges = {{{0x14C, 0x170}, {0x188, 0x1A8}, {0x1C4, 0x1C8}}};

// Session fields: hashes from the game's own unsaved-field list.
u32 H_SESSION_INT, H_SESSION_BOOL, H_SESSION_STR, H_SESSION_UINT;

// --- host memory laid out as the game's ----------------------------------------------------------

HostMemory g_mem;
game::BuildOffsets g_build = game::kBuilds[1];
uptr g_main = 0;

struct alignas(16) MainSlots {
  uptr gd_holder_ptr, gd_mgr_ptr;
  uptr wm_holder_ptr, wm_ptr;
  uptr navi_scene_holder_ptr, navi_scene_ptr;
  uptr cam_holder_ptr, cam_ptr;
  uptr cam_mgr_ptr;
  uptr link_holder_ptr, link_ptr;
};
MainSlots g_slots;

alignas(16) u8 gd_mgr_mem[0xE00];
alignas(16) u8 gd_desc0_mem[0x80];
alignas(16) u32 tbl_int[16], tbl_bool[32], tbl_float[8], tbl_enum[8], tbl_str[16], tbl_uint[8], tbl_vec3[8];
alignas(16) u8 obj_int[8][0x28], obj_bool[16][0x18], obj_float[2][0x28], obj_enum[2][0x38];
alignas(16) u8 obj_str[8][game::kStrStride];
alignas(16) char str_bufs[8][64];
alignas(16) u8 obj_uint[4][GD_UINT_STRIDE], obj_vec3[4][game::kGdVec3Stride];

alignas(16) u8 wm_mem[0x600], clock_mem[0x80], clock_vt[0x40];
alignas(16) u8 navi_scene_mem[0x500], navi_mem[0x40];

alignas(16) u8 link_mem[0x400], link_state[0x6A8], link_params[0x1C20], hp_cur_obj[0x10], hp_max_obj[0x10];

alignas(16) u8 cam_holder_mem[0x60], cam_handle_entry[0x60], cam_actor_mem[0x300], cam_comps_mem[0x400];
alignas(16) u8 cam_mgr_mem[0x80], cam_glob_mem[0x60];
struct alignas(16) CamRegion {
  u8 comp[0x1000];
  u8 scan_node[kActionBytes];
};
CamRegion cam_region;
u8* const cam_comp_mem = cam_region.comp;
alignas(16) u8 ai_comp_mem[0x100], ai_ctrl_set_mem[0x40], ai_entries_arr[16], ai_entry0[0x30], ai_entry1[0x30];
alignas(16) u8 ctrl_bad_mem[0x220], ctrl_ok_mem[0x220], unit_slots_arr[0x40], unit_bad_mem[0x80], unit_ok_mem[0x80];
alignas(16) u8 node_slots_arr[3 * 0x18], node_bad_mem[kActionBytes], node_ok_mem[kActionBytes], node_ok2_mem[kActionBytes];

// --- simulated game state and call counts --------------------------------------------------------

u32 sim_time = 21600;
int wm_save_calls, wm_load_calls, navi_load_calls, cam_snap_calls, cam_arrive_calls, preactor_calls;
bool allow_req_save = true, allow_req_load = true;
int req_save_calls, req_load_calls;
u8* last_req_save_buf;
uptr sim_link_actor;
Vec3 sim_pos{};
f64 sim_fx = 0, sim_fz = 1;
bool sim_teleport_ok = true;
int teleport_calls;
bool sim_warp_pending, sim_warp_requested, sim_warp_abandoned, sim_silent_warp_accept = true;
int warp_silent_calls;
bool sim_ev_running, sim_ev_skip_accept = true;
int ev_skip_calls;

void put_ptr(void* at, const void* p) {
  const uptr v = reinterpret_cast<uptr>(p);
  std::memcpy(at, &v, sizeof v);
}
template <typename T>
void put(void* at, T v) {
  std::memcpy(at, &v, sizeof v);
}
template <typename T>
T get(const void* at) {
  T v{};
  std::memcpy(&v, at, sizeof v);
  return v;
}
u32 off_of(const void* p) { return static_cast<u32>(reinterpret_cast<uptr>(p) - g_main); }
void set_req(game::ReqOff& f, u32 v) { std::memcpy(static_cast<void*>(&f), &v, sizeof v); }

// The game's functions.
u32 fake_clock_get(uptr) noexcept { return sim_time; }
void fake_wm_set_time(uptr, u32 sec) noexcept { sim_time = sec; }
void fake_wm_on_save(uptr) noexcept { wm_save_calls++; }
void fake_wm_on_load(uptr) noexcept { wm_load_calls++; }
uptr fake_navi_get(uptr scene) noexcept {
  assert(scene == reinterpret_cast<uptr>(navi_scene_mem));
  return reinterpret_cast<uptr>(navi_mem);
}
void fake_navi_on_load(uptr mgr) noexcept {
  assert(mgr == reinterpret_cast<uptr>(navi_mem));
  navi_load_calls++;
}
void fake_camera_snap(uptr c) noexcept {
  assert(c == reinterpret_cast<uptr>(cam_comp_mem));
  cam_snap_calls++;
}
void fake_camera_arrive(uptr c) noexcept {
  assert(c == reinterpret_cast<uptr>(cam_comp_mem));
  cam_arrive_calls++;
}
void fake_preactor_update_flags(void*) noexcept { preactor_calls++; }

// The hooks.
uptr hook_link_actor() noexcept { return sim_link_actor; }
std::optional<Vec3> hook_link_pos() noexcept { return sim_link_actor ? std::optional{sim_pos} : std::nullopt; }
std::optional<game::LinkFacing> hook_link_facing() noexcept {
  return sim_link_actor ? std::optional{game::LinkFacing{sim_fx, sim_fz}} : std::nullopt;
}
bool hook_in_cutscene() noexcept { return sim_ev_running; }
bool hook_eventskip_start() noexcept {
  ev_skip_calls++;
  return sim_ev_skip_accept && sim_ev_running;
}
u8 hook_warp_state() noexcept {
  if (sim_warp_abandoned)
    return 4;
  if (sim_warp_pending)
    return sim_warp_requested ? 1 : 2;
  return sim_warp_requested ? 3 : 0;
}
bool hook_warp_silent(std::string_view, std::string_view, bool) noexcept {
  warp_silent_calls++;
  if (!sim_silent_warp_accept)
    return false;
  sim_warp_requested = sim_warp_pending = true;
  sim_warp_abandoned = false;
  return true;
}
bool hook_request_save(uptr, void* buf) noexcept {
  req_save_calls++;
  if (!allow_req_save)
    return false;
  last_req_save_buf = static_cast<u8*>(buf);
  put_ptr(gd_desc0_mem + GD_DESC_SAVE_BUF, buf);
  gd_desc0_mem[GD_DESC_FLAGS] = GD_FLAG_SAVE_REQ | GD_FLAG_SAVE_WORK;
  return true;
}
bool hook_request_load(uptr, const void* buf) noexcept {
  req_load_calls++;
  if (!allow_req_load)
    return false;
  put_ptr(gd_desc0_mem + GD_DESC_LOAD_BUF, buf);
  gd_desc0_mem[GD_DESC_FLAGS] = GD_FLAG_LOAD_REQ;
  gd_desc0_mem[GD_DESC_LOAD_OK] = 0;
  return true;
}
bool hook_teleport(Vec3 p, const f32* rot) noexcept {
  teleport_calls++;
  if (!sim_teleport_ok)
    return false;
  sim_pos = p;
  if (rot) {
    sim_fx = rot[2];
    sim_fz = rot[0];
  }
  return true;
}

constexpr MemfileCoreHooks kCoreHooks{
    .link_actor = hook_link_actor,
    .link_pos = hook_link_pos,
    .link_facing = hook_link_facing,
    .in_cutscene = hook_in_cutscene,
    .eventskip_start = hook_eventskip_start,
    .warp_state = hook_warp_state,
    .warp_silent = hook_warp_silent,
    .request_save = hook_request_save,
    .request_load = hook_request_load,
    .teleport = hook_teleport,
};

bool hook_false() noexcept { return false; }
constexpr MemfileActorHooks kActorHooks{
    .link_actor = hook_link_actor,
    .map_loading = hook_false,
    .game_paused = hook_false,
};

// --- GameData ------------------------------------------------------------------------------------

struct TypeAt {
  u32 mgr_off;
  u32 stride;
  u32 value_off;
  u8* objects;
  u32* table;
  u32 table_size;
};
const TypeAt T_INT{game::kGdIntType, 0x28, 0x1C, &obj_int[0][0], tbl_int, 8};
const TypeAt T_BOOL{game::kGdBoolType, 0x18, 0x16, &obj_bool[0][0], tbl_bool, 16};
const TypeAt T_FLOAT{game::kGdFloatType, 0x28, 0x1C, &obj_float[0][0], tbl_float, 4};
const TypeAt T_ENUM{game::kGdEnumType, 0x38, 0x1C, &obj_enum[0][0], tbl_enum, 4};
const TypeAt T_STR{game::kGdStringType, game::kStrStride, game::kStrValue, &obj_str[0][0], tbl_str, 8};
const TypeAt T_UINT{GD_UINT_TYPE, GD_UINT_STRIDE, GD_UINT_VALUE, &obj_uint[0][0], tbl_uint, 4};
const TypeAt T_VEC3{game::kGdVec3Type, game::kGdVec3Stride, game::kGdVec3ValOff, &obj_vec3[0][0], tbl_vec3, 4};

void set_type(const TypeAt& t, uptr vtable, u32 count) {
  game::GdTypeEntry e{vtable, count, 0, reinterpret_cast<uptr>(t.objects), reinterpret_cast<uptr>(t.table), 0,
                      t.table_size};
  std::memcpy(gd_mgr_mem + t.mgr_off, &e, sizeof e);
}
void set_type_count(const TypeAt& t, u32 count) { put<u32>(gd_mgr_mem + t.mgr_off + 8, count); }

void add_entry(const TypeAt& t, u32 idx, u32 hash, i32 save_file) {
  u32 s = hash % t.table_size;
  for (u32 n = 0; n < t.table_size && t.table[2 * s] != 0; n++)
    s = (s + 1) % t.table_size;
  assert(t.table[2 * s] == 0);
  t.table[2 * s] = hash;
  t.table[2 * s + 1] = idx;
  put_ptr(t.objects + static_cast<usize>(idx) * t.stride, gd_mgr_mem);
  put<i32>(t.objects + static_cast<usize>(idx) * t.stride + GD_FIELD_SAVE_FILE, save_file);
}

u8* value_of(const TypeAt& t, u32 hash) {
  for (u32 i = 0; i < t.table_size; i++)
    if (t.table[2 * i] == hash)
      return t.objects + static_cast<usize>(t.table[2 * i + 1]) * t.stride + t.value_off;
  assert(false && "no such field");
  return nullptr;
}

void poke_int(u32 h, i32 v) {
  put(value_of(T_INT, h), v);
  put(value_of(T_INT, h) + 4, v);
}
i32 get_int(u32 h) { return get<i32>(value_of(T_INT, h)); }
// The game's GetInt's partner, SetInt(mgr, value, hash): the value and its shadow.
void fake_gd_setint(void*, i32 v, u32 h) noexcept { poke_int(h, v); }
void set_bool(u32 h, bool v) { value_of(T_BOOL, h)[0] = value_of(T_BOOL, h)[1] = v ? 1 : 0; }
bool get_bool(u32 h) { return value_of(T_BOOL, h)[0] != 0; }
char* str_of(u32 h) {
  for (u32 i = 0; i < T_STR.table_size; i++)
    if (tbl_str[2 * i] == h)
      return str_bufs[tbl_str[2 * i + 1]];
  assert(false && "no such string");
  return nullptr;
}
void set_str(u32 h, const char* s) { std::snprintf(str_of(h), 64, "%s", s); }
std::array<f32, 3> get_vec3(u32 h) { return get<std::array<f32, 3>>(value_of(T_VEC3, h)); }

// --- the player camera and its AI action nodes ------------------------------------------------------

void init_camera_chain() {
  std::memset(cam_holder_mem, 0, sizeof cam_holder_mem);
  std::memset(cam_handle_entry, 0, sizeof cam_handle_entry);
  std::memset(cam_actor_mem, 0, sizeof cam_actor_mem);
  std::memset(cam_comps_mem, 0, sizeof cam_comps_mem);
  std::memset(&cam_region, 0, sizeof cam_region);
  std::memset(cam_mgr_mem, 0, sizeof cam_mgr_mem);
  std::memset(cam_glob_mem, 0, sizeof cam_glob_mem);
  std::memset(ai_comp_mem, 0, sizeof ai_comp_mem);
  std::memset(ai_ctrl_set_mem, 0, sizeof ai_ctrl_set_mem);
  std::memset(ai_entry0, 0, sizeof ai_entry0);
  std::memset(ai_entry1, 0, sizeof ai_entry1);
  std::memset(ctrl_bad_mem, 0, sizeof ctrl_bad_mem);
  std::memset(ctrl_ok_mem, 0, sizeof ctrl_ok_mem);
  std::memset(unit_slots_arr, 0, sizeof unit_slots_arr);
  std::memset(unit_bad_mem, 0, sizeof unit_bad_mem);
  std::memset(unit_ok_mem, 0, sizeof unit_ok_mem);
  std::memset(node_slots_arr, 0, sizeof node_slots_arr);
  std::memset(node_bad_mem, 0, sizeof node_bad_mem);
  std::memset(node_ok_mem, 0, sizeof node_ok_mem);
  std::memset(node_ok2_mem, 0, sizeof node_ok2_mem);

  const uptr cam_vt = g_main + 0x10000;
  g_slots.cam_ptr = reinterpret_cast<uptr>(cam_holder_mem);
  g_slots.cam_holder_ptr = reinterpret_cast<uptr>(&g_slots.cam_ptr);
  put_ptr(cam_holder_mem + 0x38 + 8, cam_handle_entry);
  put<u32>(cam_holder_mem + 0x38 + 0x10, 7);
  put<u32>(cam_handle_entry + 0x48, 7);
  put_ptr(cam_handle_entry + 0x40, cam_actor_mem);
  put_ptr(cam_actor_mem + 0x270, cam_comps_mem);
  put_ptr(cam_comps_mem + 0x360, cam_comp_mem);
  put<uptr>(cam_comp_mem, cam_vt);
  put_ptr(cam_comp_mem + 0x38, cam_actor_mem);  // the actor the camera follows
  // The drawn camera: [[main + camera_ptr] + 0x68], its view at +0x38.
  g_slots.cam_mgr_ptr = reinterpret_cast<uptr>(cam_mgr_mem);
  put_ptr(cam_mgr_mem + 0x68, cam_glob_mem);

  // actor+0x270 -> +0x48 (AIComponent) -> +0x28 (AIControllerSet) -> entry1 (+0x18) -> unit1 -> nodes
  put_ptr(cam_comps_mem + 0x48, ai_comp_mem);
  put_ptr(ai_comp_mem + 0x28, ai_ctrl_set_mem);
  put<u32>(ai_ctrl_set_mem, 2);
  put_ptr(ai_ctrl_set_mem + 0x08, ai_entries_arr);
  put_ptr(ai_entries_arr, ai_entry0);
  put_ptr(ai_entries_arr + 8, ai_entry1);
  put_ptr(ai_entry0 + 0x18, ctrl_bad_mem);
  put_ptr(ai_entry1 + 0x18, ctrl_ok_mem);
  put_ptr(ctrl_bad_mem + 0x1F0, ctrl_bad_mem);  // the wrong actor
  put_ptr(ctrl_ok_mem + 0x1F0, cam_actor_mem);
  put<u32>(ctrl_ok_mem + 0x18, 2);
  put_ptr(ctrl_ok_mem + 0x20, unit_slots_arr);
  put_ptr(unit_slots_arr, unit_bad_mem);
  put_ptr(unit_slots_arr + 0x18, unit_ok_mem);
  put_ptr(unit_bad_mem + 0x08, ctrl_bad_mem);  // the wrong controller
  put_ptr(unit_ok_mem + 0x08, ctrl_ok_mem);
  put<u32>(unit_ok_mem + 0x28, 3);
  put_ptr(unit_ok_mem + 0x30, node_slots_arr);
  put_ptr(node_slots_arr, node_bad_mem);
  put_ptr(node_slots_arr + 0x18, node_ok_mem);
  put_ptr(node_slots_arr + 2 * 0x18, node_ok2_mem);
  // node_bad points at the wrong state; node_ok and node_ok2 share a vtable with other node indices.
  put<uptr>(node_bad_mem, cam_vt);
  put_ptr(node_bad_mem + 0x20, cam_comp_mem);
  const uptr act_vt = g_main + 0x20000;
  const uptr ok_state = reinterpret_cast<uptr>(cam_comp_mem) + CAMERA_STATE;
  put<uptr>(node_ok_mem, act_vt);
  put<u16>(node_ok_mem + 0x1C, 10);
  put<uptr>(node_ok_mem + 0x20, ok_state);
  put<uptr>(node_ok2_mem, act_vt);
  put<u16>(node_ok2_mem + 0x1C, 25);
  put<uptr>(node_ok2_mem + 0x20, ok_state);
}

void register_default_regions() {
  g_mem.clear();
  g_mem.add(&g_slots, sizeof g_slots);
  g_mem.add(gd_mgr_mem, sizeof gd_mgr_mem);
  g_mem.add(gd_desc0_mem, sizeof gd_desc0_mem);
  g_mem.add(wm_mem, sizeof wm_mem);
  g_mem.add(clock_mem, sizeof clock_mem);
  g_mem.add(clock_vt, sizeof clock_vt, false);
  g_mem.add(navi_scene_mem, sizeof navi_scene_mem);
  g_mem.add(navi_mem, sizeof navi_mem);
  for (const auto* t : {&T_INT, &T_BOOL, &T_FLOAT, &T_ENUM, &T_STR, &T_UINT, &T_VEC3})
    g_mem.add(t->table, t->table_size * 8u, false);
  g_mem.add(obj_int, sizeof obj_int);
  g_mem.add(obj_bool, sizeof obj_bool);
  g_mem.add(obj_float, sizeof obj_float);
  g_mem.add(obj_enum, sizeof obj_enum);
  g_mem.add(obj_str, sizeof obj_str);
  g_mem.add(str_bufs, sizeof str_bufs);
  g_mem.add(obj_uint, sizeof obj_uint);
  g_mem.add(obj_vec3, sizeof obj_vec3);
  g_mem.add(link_mem, sizeof link_mem);
  g_mem.add(link_state, sizeof link_state);
  g_mem.add(link_params, sizeof link_params);
  g_mem.add(hp_cur_obj, sizeof hp_cur_obj);
  g_mem.add(hp_max_obj, sizeof hp_max_obj);
  g_mem.add(cam_holder_mem, sizeof cam_holder_mem, false);
  g_mem.add(cam_handle_entry, sizeof cam_handle_entry, false);
  g_mem.add(cam_actor_mem, sizeof cam_actor_mem);
  g_mem.add(cam_comps_mem, sizeof cam_comps_mem, false);
  g_mem.add(&cam_region, sizeof cam_region);
  g_mem.add(cam_mgr_mem, sizeof cam_mgr_mem);
  g_mem.add(cam_glob_mem, sizeof cam_glob_mem);
  g_mem.add(ai_comp_mem, sizeof ai_comp_mem, false);
  g_mem.add(ai_ctrl_set_mem, sizeof ai_ctrl_set_mem, false);
  g_mem.add(ai_entries_arr, sizeof ai_entries_arr, false);
  g_mem.add(ai_entry0, sizeof ai_entry0, false);
  g_mem.add(ai_entry1, sizeof ai_entry1, false);
  g_mem.add(ctrl_bad_mem, sizeof ctrl_bad_mem, false);
  g_mem.add(ctrl_ok_mem, sizeof ctrl_ok_mem, false);
  g_mem.add(unit_slots_arr, sizeof unit_slots_arr, false);
  g_mem.add(unit_bad_mem, sizeof unit_bad_mem, false);
  g_mem.add(unit_ok_mem, sizeof unit_ok_mem, false);
  g_mem.add(node_slots_arr, sizeof node_slots_arr, false);
  g_mem.add(node_bad_mem, sizeof node_bad_mem);
  g_mem.add(node_ok_mem, sizeof node_ok_mem);
  g_mem.add(node_ok2_mem, sizeof node_ok2_mem);
}

i32 hp() { return get<i32>(hp_cur_obj + 8); }
void set_hp(i32 cur, i32 max) {
  put<i32>(hp_cur_obj + 8, cur);
  put<i32>(hp_max_obj + 8, max);
}

MemfileFeature& mf() { return memfile_feature(); }
u8 phase() { return mf().phase_index(); }
void frame() { mf().on_frame(true); }

void clear_notices() {
  render::LogFrame lf{};
  for (int i = 0; i < 2000; i++)
    render::tick_notices(lf);
}
bool noticed(std::string_view text) {
  render::LogFrame lf{};
  render::tick_notices(lf);
  for (usize i = 0; i < lf.count; i++)
    if (std::string_view(lf.entries[i].text.data()) == text.substr(0, 48))  // a log line's width
      return true;
  return false;
}

// Back to idle (a test leaves the state machine idle; this only makes sure of it).
void settle_idle() {
  for (int i = 0; i < 4000 && phase() != kIdle; i++)
    frame();
}

void init_env() {
  // Main sits just below everything the game's code and data stand in for.
  uptr lo = reinterpret_cast<uptr>(&fake_clock_get);
  for (uptr p : {reinterpret_cast<uptr>(&g_slots), reinterpret_cast<uptr>(gd_mgr_mem),
                 reinterpret_cast<uptr>(&fake_wm_set_time), reinterpret_cast<uptr>(&fake_preactor_update_flags),
                 reinterpret_cast<uptr>(&fake_camera_snap), reinterpret_cast<uptr>(clock_vt),
                 reinterpret_cast<uptr>(&fake_gd_setint)})
    lo = std::min(lo, p);
  g_main = (lo - 0x4000u) & ~uptr{0xFFF};
  assert(reinterpret_cast<uptr>(&fake_clock_get) - g_main < 0x3C80000u);

  g_build = game::kBuilds[1];
  // Everything this test doesn't stand in for is unknown: nothing calls into the host's memory.
  for (game::ReqOff* f : {&g_build.pouch_mgr_ptr, &g_build.disp_ptr, &g_build.actor_mgr_ptr,
                          &g_build.scene_mgr_ptr, &g_build.vt_autosave, &g_build.event_mgr_ptr,
                          &g_build.player_nayru_reset, &g_build.vt_warp_mgr, &g_build.warp_mgr_place,
                          &g_build.global_random_ptr, &g_build.vt_timer_mgr, &g_build.vt_minigame_mgr})
    set_req(*f, 0);
  set_req(g_build.gd_mgr_ptr, off_of(&g_slots.gd_holder_ptr));
  set_req(g_build.vt_bool_type, 0x101000);
  set_req(g_build.vt_float_type, 0x102000);
  set_req(g_build.vt_enum_type, 0x103000);
  set_req(g_build.wm_ptr, off_of(&g_slots.wm_holder_ptr));
  set_req(g_build.wm_set_time, off_of(reinterpret_cast<const void*>(&fake_wm_set_time)));
  set_req(g_build.wm_on_save, off_of(reinterpret_cast<const void*>(&fake_wm_on_save)));
  set_req(g_build.wm_on_load, off_of(reinterpret_cast<const void*>(&fake_wm_on_load)));
  set_req(g_build.navi_scene_ptr, off_of(&g_slots.navi_scene_holder_ptr));
  set_req(g_build.navi_get, off_of(reinterpret_cast<const void*>(&fake_navi_get)));
  set_req(g_build.navi_on_load, off_of(reinterpret_cast<const void*>(&fake_navi_on_load)));
  set_req(g_build.camera_ptr, off_of(&g_slots.cam_mgr_ptr));
  set_req(g_build.player_camera_snap, off_of(reinterpret_cast<const void*>(&fake_camera_snap)));
  set_req(g_build.preactor_update_flags, off_of(reinterpret_cast<const void*>(&fake_preactor_update_flags)));
  set_req(g_build.vt_linkobj, 0x104000);
  set_req(g_build.vt_param, 0x105000);
  // GameData is ready once the first Int object holds the Int vtable (the objects' first word is
  // the manager here); Int values are read directly, as the game's GetInt can't run on the host.
  set_req(g_build.vt_int_field, off_of(gd_mgr_mem));
  set_req(g_build.gd_setint, off_of(reinterpret_cast<const void*>(&fake_gd_setint)));
  g_build.gd_getint = std::nullopt;
  set_req(g_build.player_camera_holder, off_of(&g_slots.cam_holder_ptr));
  set_req(g_build.player_camera_arrive, off_of(reinterpret_cast<const void*>(&fake_camera_arrive)));
  g_build.link_paths = {};
  g_build.link_paths[0] = {off_of(&g_slots.link_holder_ptr), 0};

  // WorldMgr and its clock, NaviMgr.
  std::memset(wm_mem, 0, sizeof wm_mem);
  std::memset(clock_mem, 0, sizeof clock_mem);
  std::memset(clock_vt, 0, sizeof clock_vt);
  g_slots.wm_ptr = reinterpret_cast<uptr>(wm_mem);
  g_slots.wm_holder_ptr = reinterpret_cast<uptr>(&g_slots.wm_ptr);
  put_ptr(wm_mem + 0x578, clock_mem);
  put_ptr(clock_mem, clock_vt);
  put<uptr>(clock_vt + 0x30, reinterpret_cast<uptr>(&fake_clock_get));
  g_slots.navi_scene_ptr = reinterpret_cast<uptr>(navi_scene_mem);
  g_slots.navi_scene_holder_ptr = reinterpret_cast<uptr>(&g_slots.navi_scene_ptr);

  // Link: the game's own chain to him (for his life), his life and its maximum.
  std::memset(link_mem, 0, sizeof link_mem);
  g_slots.link_ptr = reinterpret_cast<uptr>(link_mem);
  g_slots.link_holder_ptr = reinterpret_cast<uptr>(&g_slots.link_ptr);
  put<uptr>(link_mem, g_main + g_build.vt_linkobj);
  put_ptr(link_mem + 0x8, link_state);
  put_ptr(link_state + 0x6A0, link_params);
  put_ptr(link_params + 0x1C10, hp_cur_obj);
  put_ptr(link_params + 0x1C18, hp_max_obj);
  put<uptr>(hp_cur_obj, g_main + g_build.vt_param);
  put<uptr>(hp_max_obj, g_main + g_build.vt_param);

  // GameDataMgr, descriptor 0 and the typed fields.
  std::memset(gd_mgr_mem, 0, sizeof gd_mgr_mem);
  std::memset(gd_desc0_mem, 0, sizeof gd_desc0_mem);
  g_slots.gd_mgr_ptr = reinterpret_cast<uptr>(gd_mgr_mem);
  g_slots.gd_holder_ptr = reinterpret_cast<uptr>(&g_slots.gd_mgr_ptr);
  put<u32>(gd_mgr_mem + GD_MGR_FILE_COUNT, 1);
  put_ptr(gd_mgr_mem + GD_MGR_FILES_PTR, gd_desc0_mem);
  put<u32>(gd_desc0_mem + GD_DESC_BUF_SIZE, 1024);
  for (const auto* t : {&T_INT, &T_BOOL, &T_FLOAT, &T_ENUM, &T_STR, &T_UINT, &T_VEC3})
    std::memset(t->table, 0, t->table_size * 8u);
  std::memset(obj_int, 0, sizeof obj_int);
  std::memset(obj_bool, 0, sizeof obj_bool);
  std::memset(obj_float, 0, sizeof obj_float);
  std::memset(obj_enum, 0, sizeof obj_enum);
  std::memset(obj_str, 0, sizeof obj_str);
  std::memset(str_bufs, 0, sizeof str_bufs);
  std::memset(obj_uint, 0, sizeof obj_uint);
  std::memset(obj_vec3, 0, sizeof obj_vec3);
  set_type(T_INT, 1, 4);
  set_type(T_BOOL, g_main + g_build.vt_bool_type, 9);
  set_type(T_FLOAT, g_main + g_build.vt_float_type, 1);
  set_type(T_ENUM, g_main + g_build.vt_enum_type, 1);
  set_type(T_STR, 5, 6);
  set_type(T_UINT, 6, 2);
  set_type(T_VEC3, 7, 2);
  add_entry(T_INT, 0, F_MAGIC, 0);
  add_entry(T_INT, 1, F_RESET_GIMMICK_OPT, -1);
  add_entry(T_INT, 2, H_SESSION_INT, -1);
  add_entry(T_INT, 3, 0x11111111u, 0);  // a saved int
  add_entry(T_BOOL, 0, F_IS_LOADING_BANC, -1);
  add_entry(T_BOOL, 1, F_IS_CHILDHOOD, 0);
  add_entry(T_BOOL, 2, F_REQ_RESET_GIMMICK, -1);
  add_entry(T_BOOL, 3, F_ALREADY_RESET_LOAD, -1);
  add_entry(T_BOOL, 4, F_SET_CHILD_MANUALLY, -1);
  add_entry(T_BOOL, 5, F_OVERRIDE_TRAVERSE, -1);
  add_entry(T_BOOL, 6, F_IS_GAME_OVER, -1);
  add_entry(T_BOOL, 7, H_SESSION_BOOL, -1);
  add_entry(T_BOOL, 8, F_IS_PAUSE, -1);
  add_entry(T_FLOAT, 0, 0x22222222u, 0);
  add_entry(T_ENUM, 0, 0x33333333u, 0);
  for (u32 i = 0; i < 6; i++) {
    put_ptr(obj_str[i] + game::kStrValue, str_bufs[i]);
    put<u32>(obj_str[i] + game::kStrValue + sizeof(uptr), 64);
  }
  add_entry(T_STR, 0, GD_STR_MAP, 0);
  add_entry(T_STR, 1, GD_STR_SPAWN, 0);
  add_entry(T_STR, 2, GD_STR_EVENT, -1);
  add_entry(T_STR, 3, GD_STR_STARTER, -1);
  add_entry(T_STR, 4, GD_STR_NEXT_MAP, -1);
  add_entry(T_STR, 5, H_SESSION_STR, -1);
  add_entry(T_UINT, 0, GD_UINT_KNOWN, 0);
  add_entry(T_UINT, 1, H_SESSION_UINT, -1);
  add_entry(T_VEC3, 0, GD_VEC3_KNOWN, 0);
  add_entry(T_VEC3, 1, F_OVERRIDE_TRAVERSE_POS, -1);

  init_camera_chain();
  register_default_regions();
  game::set_active_env(game::GameEnv{&g_mem, g_main, &g_build});
  memfile_set_core_hooks(&kCoreHooks);
  memfile_set_actor_hooks(&kActorHooks);
  clear_post_load_jobs();

  // A test leaves the state machine idle; empty every slot.
  assert(phase() == kIdle);
  for (usize i = 0; i < kMemfileSlots; i++)
    mf().clear_slot(i);
  mf().set_active_slot(0);
  mf().set_fast_reload(true);

  sim_link_actor = reinterpret_cast<uptr>(link_mem);
  set_hp(12, 20);
  sim_pos = Vec3{1, 2, 3};
  sim_fx = 0;
  sim_fz = 1;
  sim_time = 21600;
  sim_teleport_ok = true;
  sim_warp_pending = sim_warp_requested = sim_warp_abandoned = sim_ev_running = false;
  sim_silent_warp_accept = sim_ev_skip_accept = true;
  allow_req_save = allow_req_load = true;
  wm_save_calls = wm_load_calls = navi_load_calls = cam_snap_calls = cam_arrive_calls = preactor_calls = 0;
  req_save_calls = req_load_calls = teleport_calls = warp_silent_calls = ev_skip_calls = 0;
  last_req_save_buf = nullptr;
  set_str(GD_STR_MAP, "HyruleField_Adult");
  set_str(GD_STR_SPAWN, "StartPos_00");
  poke_int(F_MAGIC, 48);
  set_bool(F_IS_CHILDHOOD, false);
  clear_notices();
}

void complete_mock_save(u32 magic, u32 written, const char* tag) {
  assert(last_req_save_buf);
  std::memcpy(last_req_save_buf, &magic, 4);
  if (tag)
    std::snprintf(reinterpret_cast<char*>(last_req_save_buf) + 8, 64, "%s", tag);
  put<u32>(gd_desc0_mem + GD_DESC_WRITTEN, written);
  gd_desc0_mem[GD_DESC_FLAGS] = 0;
  gd_mgr_mem[GD_MGR_SYNC_BUSY] = 0;
  put<i32>(gd_mgr_mem + GD_MGR_ACTIVE_SAVES, 0);
}

void complete_mock_load(bool ok) {
  gd_desc0_mem[GD_DESC_FLAGS] = 0;
  gd_desc0_mem[GD_DESC_LOAD_OK] = ok ? 1 : 0;
}

const char* save_tag(usize slot) { return reinterpret_cast<const char*>(mf().slot(slot).save_buf.data() + 8); }

// --- Test 1: async save & staging isolation ------------------------------------------------------

void test_async_save_and_staging() {
  init_env();
  poke_int(H_SESSION_INT, 77);
  set_bool(H_SESSION_BOOL, true);
  set_str(H_SESSION_STR, "sess_val_1");
  put<u32>(value_of(T_UINT, H_SESSION_UINT), 0xCAFEBABEu);

  // Refused first: the request is retried every frame until the game takes it.
  allow_req_save = false;
  assert(mf().save_slot(0) && phase() == kSavingReq && mf().busy());
  frame();
  assert(phase() == kSavingReq && req_save_calls == 2);
  allow_req_save = true;
  frame();
  assert(phase() == kSavingWait && wm_save_calls == 1);
  // Not finished while the request, the worker, an active save or the sync are still on.
  put<i32>(gd_mgr_mem + GD_MGR_ACTIVE_SAVES, 1);
  frame();
  assert(phase() == kSavingWait);

  complete_mock_save(kGdSaveMagic, 128, "SLOT0_V1");
  frame();
  assert(phase() == kIdle && mf().slot(0).occupied && mf().slot(0).save_buf.size() == 128);
  assert(std::strcmp(save_tag(0), "SLOT0_V1") == 0);
  assert(mf().status_text().empty());
  const u8* committed_v1_buf = mf().slot(0).save_buf.data();
  // The session's ints, bools, strings and UInts are kept (save_file -1 only).
  const auto& s0 = mf().slot(0);
  bool have_int = false, have_bool = false, have_uint = false, have_saved = false;
  for (u32 i = 0; i < s0.s_scalar_count; i++) {
    const auto& e = s0.s_scalars.as<SessionScalar>()[i];
    have_int |= e.hash == H_SESSION_INT && e.kind == static_cast<u8>(SessionKind::Int) && get<i32>(e.val.data()) == 77;
    have_bool |= e.hash == H_SESSION_BOOL && e.kind == static_cast<u8>(SessionKind::Bool) && e.val[0] == 1;
    have_uint |= e.hash == H_SESSION_UINT && e.kind == static_cast<u8>(SessionKind::Uint) &&
                 get<u32>(e.val.data()) == 0xCAFEBABEu;
    have_saved |= e.hash == 0x11111111u;
  }
  assert(have_int && have_bool && have_uint && !have_saved);
  assert(s0.s_str_count == 1 && s0.s_strs.as<SessionStr>()[0].hash == H_SESSION_STR &&
         std::strcmp(s0.s_strs.as<SessionStr>()[0].val.data(), "sess_val_1") == 0);

  // A bad magic on an overwrite leaves slot 0 as it was.
  assert(mf().save_slot(0) && phase() == kSavingWait);
  complete_mock_save(0xDEADBEEFu, 128, "BAD_MAGIC");
  frame();
  assert(phase() == kIdle && mf().slot(0).occupied && mf().slot(0).save_buf.data() == committed_v1_buf);
  assert(std::strcmp(save_tag(0), "SLOT0_V1") == 0);
  assert(noticed("can't save a memfile: game data not readable"));

  // A timeout while the worker still owns the buffer keeps it, never freed early.
  assert(mf().save_slot(0) && phase() == kSavingWait);
  u8* inflight = last_req_save_buf;
  gd_desc0_mem[GD_DESC_FLAGS] = GD_FLAG_SAVE_WORK;
  for (int i = 0; i <= SAVE_WAIT_TIMEOUT + 1; i++)
    frame();
  assert(phase() == kIdle && mf().slot(0).save_buf.data() == committed_v1_buf);
  assert(noticed("can't save a memfile: save timed out"));
  assert(mf().pool().owns(inflight));
  clear_notices();
  assert(!mf().save_slot(0) && noticed("memfile is busy"));  // the worker still holds the buffer
  // Nor import nor export while it does.
  test::FakeFileSystem fs;
  (void)fs.mount();
  assert(!mf().export_slot(0, fs, "sdmc:/x.szm", "x"));

  // The worker finishes: retired on the next frame.
  gd_desc0_mem[GD_DESC_FLAGS] = 0;
  frame();
  assert(mf().save_slot(0));
  complete_mock_save(kGdSaveMagic, 96, "SLOT0_V2");
  frame();
  assert(phase() == kIdle && mf().slot(0).save_buf.size() == 96);
  std::puts("PASS: async save retry, staging preservation on failure, inflight worker buffer retirement");
}

// --- Test 2: a full reload touches no live GameData before the map change is taken ----------------

void test_full_reload_no_early_corruption() {
  init_env();
  assert(mf().save_slot(0));
  complete_mock_save(kGdSaveMagic, 128, "SAVED");
  frame();
  assert(mf().slot(0).occupied);

  set_str(GD_STR_MAP, "Market_Child");
  poke_int(H_SESSION_INT, 999);

  // A: the event request is refused at once.
  sim_silent_warp_accept = false;
  clear_notices();
  assert(!mf().load_slot(0) && phase() == kIdle && req_load_calls == 0);
  assert(noticed("can't load a memfile now: the game refused the map change"));
  assert(get_int(H_SESSION_INT) == 999);
  assert(!get_bool(F_ALREADY_RESET_LOAD) && !get_bool(F_OVERRIDE_TRAVERSE) && !get_bool(F_SET_CHILD_MANUALLY));

  // B: taken, but the reservation is abandoned.
  sim_silent_warp_accept = true;
  assert(mf().load_slot(0) && phase() == kWaitLoading);
  sim_warp_requested = false;
  sim_warp_pending = false;
  sim_warp_abandoned = true;
  frame();
  assert(phase() == kIdle && req_load_calls == 0);
  assert(get_int(H_SESSION_INT) == 999 && !get_bool(F_OVERRIDE_TRAVERSE));

  // C: reserved, but the load never starts within LOAD_START_TIMEOUT.
  assert(mf().load_slot(0) && phase() == kWaitLoading);
  sim_warp_pending = false;
  for (int i = 0; i <= LOAD_START_TIMEOUT + 1; i++)
    frame();
  assert(phase() == kIdle && req_load_calls == 0);
  assert(noticed("memfile load: the map didn't reload"));
  assert(get_int(H_SESSION_INT) == 999 && !get_bool(F_OVERRIDE_TRAVERSE));
  assert(!get_bool(F_ALREADY_RESET_LOAD) && !get_bool(F_SET_CHILD_MANUALLY));
  std::puts("PASS: full reload refusal/timeout touches zero live GameData and clears overrides");
}

// --- Test 3: full reload happy path --------------------------------------------------------------

void test_full_reload_happy_path() {
  init_env();
  set_str(GD_STR_MAP, "DekuTree");
  set_str(GD_STR_SPAWN, "StartPos_01");
  set_bool(F_IS_CHILDHOOD, true);
  sim_pos = Vec3{10.0f, 20.0f, 30.0f};
  sim_fx = 1.0;
  sim_fz = 0.0;
  set_hp(16, 20);
  poke_int(F_MAGIC, 32);
  sim_time = 36000;
  poke_int(H_SESSION_INT, 321);
  set_str(H_SESSION_STR, "deku_talked");
  u8* cam_st = cam_comp_mem + CAMERA_STATE;
  const std::array<f32, 3> saved_eye = {12.0f, 22.0f, 35.0f};
  std::memcpy(cam_st + 0x450, saved_eye.data(), 12);
  std::memcpy(cam_glob_mem + 0x38, saved_eye.data(), 12);

  assert(mf().save_slot(0));
  complete_mock_save(kGdSaveMagic, 256, "DEKU_SAVE");
  frame();
  assert(mf().slot(0).occupied && mf().slot(0).is_child == true);
  assert(mf().slot(0).start == "StartPos_01");  // Sequence_ReservedNextStartPosName

  // Another map, so a full reload is chosen.
  const uptr old_link = reinterpret_cast<uptr>(link_mem);
  set_str(GD_STR_MAP, "HyruleField_Child");
  set_str(GD_STR_EVENT, "OldBootEvent");
  set_str(GD_STR_STARTER, "OldStarter");
  poke_int(H_SESSION_INT, 0);
  set_str(H_SESSION_STR, "");
  set_hp(4, 20);
  poke_int(F_MAGIC, 0);
  sim_pos = Vec3{0, 0, 0};
  sim_fx = 0;
  sim_fz = 1;
  sim_time = 0;

  assert(mf().load_slot(0) && phase() == kWaitLoading && warp_silent_calls == 1);
  assert(mf().status_text() == "loading memfile 1" && mf().loading());
  // The reservation is done: the overrides are set, the boot event cleared, GameData not yet loaded.
  sim_warp_pending = false;
  frame();
  assert(get_bool(F_ALREADY_RESET_LOAD) && get_bool(F_SET_CHILD_MANUALLY) && get_bool(F_OVERRIDE_TRAVERSE));
  const auto ov = get_vec3(F_OVERRIDE_TRAVERSE_POS);
  assert(ov[0] == 10.0f && ov[1] == 20.0f && ov[2] == 30.0f);
  assert(std::strcmp(str_of(GD_STR_EVENT), "") == 0 && std::strcmp(str_of(GD_STR_STARTER), "") == 0);
  assert(req_load_calls == 0);

  // The map starts loading: GameData's load is asked for.
  set_bool(F_IS_LOADING_BANC, true);
  sim_link_actor = 0;
  frame();
  assert(req_load_calls == 1 && phase() == kFullWaitGd);
  frame();
  assert(phase() == kFullWaitGd);

  // The deserializer is done.
  set_str(GD_STR_MAP, "DekuTree");
  set_bool(F_IS_CHILDHOOD, true);
  poke_int(F_MAGIC, 32);
  complete_mock_load(true);
  frame();
  assert(phase() == kWaitArrival);
  assert(get_int(H_SESSION_INT) == 321 && std::strcmp(str_of(H_SESSION_STR), "deku_talked") == 0);
  assert(wm_load_calls == 1 && navi_load_calls == 1 && sim_time == 36000);

  // The map has loaded, with a new Link.
  set_bool(F_IS_LOADING_BANC, false);
  sim_link_actor = old_link + 8;
  frame();
  assert(phase() == kWaitSettle && mf().status_text() == "loading memfile 1: placing Link");
  assert(!get_bool(F_OVERRIDE_TRAVERSE) && !get_bool(F_SET_CHILD_MANUALLY) && !get_bool(F_ALREADY_RESET_LOAD));
  assert(!get_bool(F_REQ_RESET_GIMMICK));

  for (int i = 0; i < QUIET_FRAMES; i++)
    frame();
  assert(phase() == kMoving && teleport_calls == 1 && hp() == 16 && get_int(F_MAGIC) == 32);
  // Teleported with his facing.
  assert(sim_fx == 1.0 && sim_fz == 0.0 && sim_pos.x == 10.0f);

  frame();
  assert(phase() == kMoving);  // frame 1 is never taken
  frame();
  assert(phase() == kCamera);

  std::memcpy(cam_st + 0x450, saved_eye.data(), 12);
  for (int i = 0; i < CAMERA_WRITE_FRAMES; i++)
    frame();
  // Written, then watched: a fresh map can turn the camera back to its default. Not busy meanwhile.
  assert(phase() == kCamera && !mf().busy() && !mf().loading() && mf().status_text().empty());
  assert(cam_snap_calls == CAMERA_WRITE_FRAMES && cam_arrive_calls == 0);
  frame();
  assert(phase() == kCamera);

  // The map turns it 90 degrees: put back at once, the writes run again.
  const std::array<f32, 3> turned_eye = {saved_eye[2], saved_eye[1], -saved_eye[0]};
  std::memcpy(cam_glob_mem + 0x38, turned_eye.data(), 12);
  frame();
  assert(phase() == kCamera && cam_snap_calls == CAMERA_WRITE_FRAMES + 1);
  std::memcpy(cam_glob_mem + 0x38, saved_eye.data(), 12);
  for (int i = 1; i < CAMERA_WRITE_FRAMES; i++)
    frame();
  assert(phase() == kCamera && cam_snap_calls == 2 * CAMERA_WRITE_FRAMES);
  for (int i = 0; i < CAMERA_GUARD; i++)
    frame();
  assert(phase() == kIdle && cam_snap_calls == 2 * CAMERA_WRITE_FRAMES);

  // A save during the guard ends it rather than being refused as busy.
  sim_link_actor = old_link;
  assert(mf().load_slot(0));  // same map and age: fast
  assert(phase() == kFastWaitGd);
  complete_mock_load(true);
  for (int i = 0; i < 200 && phase() != kIdle; i++) {
    frame();
    if (phase() == kFastWaitReset)
      set_bool(F_REQ_RESET_GIMMICK, false);
  }
  assert(phase() == kIdle);
  std::puts("PASS: silent full reload happy path through GD, session, world/navi, link, and camera");
}

// --- Test 4: fast same-map ResetGimmick, its fallbacks, refusals ---------------------------------

void test_fast_same_map_reset_gimmick() {
  for (int child_flag = 0; child_flag <= 1; child_flag++) {
    init_env();
    set_str(GD_STR_MAP, "KokiriForest");
    set_bool(F_IS_CHILDHOOD, child_flag != 0);
    sim_pos = Vec3{5.0f, 1.0f, -4.0f};
    sim_fx = 0.0;
    sim_fz = 1.0;
    set_hp(14, 20);
    poke_int(F_MAGIC, 24);
    poke_int(H_SESSION_INT, 555);
    sim_time = 43200;

    assert(mf().save_slot(0));
    complete_mock_save(kGdSaveMagic, 200, "FAST_SLOT");
    frame();
    assert(mf().slot(0).occupied && mf().slot(0).is_child == (child_flag != 0));

    sim_pos = Vec3{99.0f, 50.0f, 99.0f};
    set_hp(6, 20);
    poke_int(F_MAGIC, 4);
    poke_int(H_SESSION_INT, 1);
    sim_time = 1000;

    assert(mf().load_slot(0) && phase() == kFastWaitGd && warp_silent_calls == 0);
    // GameData not loaded yet: nothing restored, the load waits (LOAD_REQ).
    frame();
    assert(phase() == kFastWaitGd && get_int(H_SESSION_INT) == 1);
    poke_int(F_MAGIC, 24);
    complete_mock_load(true);
    frame();
    assert(phase() == kFastMovePre && wm_load_calls == 1 && navi_load_calls == 1);
    assert(hp() == 14 && sim_time == 43200 && get_int(H_SESSION_INT) == 555);
    assert(mf().status_text() == "loading memfile 1: placing Link");

    frame();
    assert(phase() == kFastMovePre);
    frame();
    assert(phase() == kFastWaitReset);
    assert(get_bool(F_REQ_RESET_GIMMICK) && get_int(F_RESET_GIMMICK_OPT) == 0 && preactor_calls == 1);

    // ResetGimmick nudges MP before clearing the request.
    poke_int(F_MAGIC, 0);
    frame();
    set_bool(F_REQ_RESET_GIMMICK, false);
    frame();
    assert(get_int(F_MAGIC) == 24 && phase() == kMoving);

    frame();
    frame();
    assert(phase() == kCamera);
    // In place: no handover to wait for, so the writes start at once.
    for (int i = 0; i < CAMERA_WRITE_FRAMES - 1; i++)
      frame();
    assert(phase() == kCamera);
    frame();
    assert(phase() == kIdle && cam_arrive_calls == 1 && mf().status_text().empty());
    cam_arrive_calls = 0;

    // A full reload for the 4 disqualifiers; a cutscene that can't be ended refuses the load.
    for (int why = 0; why < 5; why++) {
      settle_idle();
      sim_warp_pending = sim_warp_requested = sim_warp_abandoned = false;
      settle_idle();
      mf().set_fast_reload(true);
      set_str(GD_STR_MAP, "KokiriForest");
      set_bool(F_IS_CHILDHOOD, child_flag != 0);
      set_bool(F_IS_GAME_OVER, false);
      sim_ev_running = false;
      set_hp(12, 20);
      warp_silent_calls = 0;
      if (why == 0)
        set_bool(F_IS_CHILDHOOD, child_flag == 0);
      if (why == 1)
        sim_ev_running = true;
      if (why == 2)
        mf().set_fast_reload(false);
      if (why == 3)
        set_bool(F_IS_GAME_OVER, true);
      if (why == 4)
        set_hp(0, 20);
      if (why == 1) {
        sim_ev_skip_accept = false;
        assert(!mf().load_slot(0) && phase() == kIdle && warp_silent_calls == 0);
        sim_ev_skip_accept = true;
      } else {
        assert(mf().load_slot(0) && phase() == kWaitLoading && warp_silent_calls == 1);
        // Let it fail (the map never reloads) to get back to idle.
        sim_warp_requested = false;
        frame();
        assert(phase() == kIdle);
      }
    }

    // Refused outright: saving or loading while paused, saving in a cutscene or a game over.
    sim_warp_pending = sim_warp_requested = sim_warp_abandoned = false;
    sim_ev_running = false;
    set_bool(F_IS_GAME_OVER, false);
    set_bool(F_IS_PAUSE, true);
    clear_notices();
    assert(!mf().load_slot(0) && phase() == kIdle && noticed("can't load a memfile while the game is paused"));
    assert(!mf().save_slot(1) && phase() == kIdle && noticed("can't save a memfile while the game is paused"));
    set_bool(F_IS_PAUSE, false);
    sim_ev_running = true;
    assert(!mf().save_slot(1) && phase() == kIdle && noticed("can't save a memfile during a cutscene"));
    sim_ev_running = false;
    set_bool(F_IS_GAME_OVER, true);
    assert(!mf().save_slot(1) && phase() == kIdle && noticed("can't save a memfile during a game over"));
    set_bool(F_IS_GAME_OVER, false);
    set_bool(F_IS_LOADING_BANC, true);
    assert(!mf().save_slot(1) && noticed("can't save a memfile while a map is loading"));
    assert(!mf().load_slot(0) && noticed("a map is already loading"));
    set_bool(F_IS_LOADING_BANC, false);
  }
  std::puts("PASS: fast same-map ResetGimmick (child & adult), 4 full-reload fallbacks, cutscene/pause refusals");
}

// --- Test 6: the camera's AI action nodes, the scan fallback, safety ------------------------------

void test_camera_ai_chain() {
  init_env();
  u8* turn = cam_comp_mem + CAMERA_STATE + CAMERA_TURN_OFF;
  for (u32 o = 0; o < CAMERA_TURN_BYTES; o += 4)
    put<f32>(turn + o, 10.0f + static_cast<f32>(o / 4));
  for (const auto& r : kActionRanges) {
    for (u32 o = r[0]; o < r[1]; o += 4) {
      put<f32>(node_ok_mem + o, 100.0f + static_cast<f32>(o));
      put<f32>(node_ok2_mem + o, 200.0f + static_cast<f32>(o));
    }
  }

  MemfileSlot snap{};
  memfile_camera_take(snap);
  assert(snap.have_camera && snap.have_component && snap.camera_actions == 2);
  assert(snap.action_node_idx[0] == 10 && snap.action_node_idx[1] == 25);

  for (u32 o = 0; o < CAMERA_TURN_BYTES; o += 4)
    put<f32>(turn + o, 999.0f);
  for (const auto& r : kActionRanges) {
    for (u32 o = r[0]; o < r[1]; o += 4) {
      put<f32>(node_ok_mem + o, -555.0f);
      put<f32>(node_ok2_mem + o, -555.0f);
    }
  }
  // A non-float in the live turn block is left alone.
  put<u32>(turn + 4, 0x7FC00000u);

  memfile_camera_put_component(snap);
  memfile_camera_put_actions(snap, true);
  assert(memfile_camera_put(snap) && cam_snap_calls == 1);
  for (u32 o = 0; o < CAMERA_TURN_BYTES; o += 4) {
    if (o == 4)
      assert(get<u32>(turn + o) == 0x7FC00000u);
    else
      assert(get<f32>(turn + o) == 10.0f + static_cast<f32>(o / 4));
  }
  for (const auto& r : kActionRanges) {
    for (u32 o = r[0]; o < r[1]; o += 4) {
      assert(get<f32>(node_ok_mem + o) == 100.0f + static_cast<f32>(o));
      assert(get<f32>(node_ok2_mem + o) == 200.0f + static_cast<f32>(o));
    }
  }

  // Corrupted back-pointers: the AI chain finds nothing, and with no memory region known for the
  // camera component there is nothing to scan.
  const uptr wrong = 0x1234;
  put<uptr>(unit_ok_mem + 0x08, wrong);
  MemfileSlot probe{};
  memfile_camera_take(probe);
  assert(probe.camera_actions == 0);

  // The fallback: a bounded scan of the component's own writable region finds an action node there (its
  // vtable in main, +0x20 pointing at the camera state); one with a vtable outside main is not one.
  {
    auto& svc = test::fake_svc();
    svc.reset();
    svc.add_region(&cam_region, sizeof cam_region, static_cast<u32>(platform::MemPerm::ReadWrite));
    u8* scan = cam_region.scan_node;
    put<uptr>(scan, g_main + 0x20000);
    put<u16>(scan + 0x1C, 33);
    put<uptr>(scan + 0x20, reinterpret_cast<uptr>(cam_comp_mem) + CAMERA_STATE);
    for (const auto& r : kActionRanges)
      for (u32 o = r[0]; o < r[1]; o += 4)
        put<f32>(scan + o, 300.0f + static_cast<f32>(o));
    MemfileSlot scanned{};
    memfile_camera_take(scanned);
    assert(scanned.camera_actions == 1 && scanned.action_node_idx[0] == 33);
    for (const auto& r : kActionRanges)
      for (u32 o = r[0]; o < r[1]; o += 4)
        put<f32>(scan + o, -1.0f);
    memfile_camera_put_actions(scanned, true);
    for (const auto& r : kActionRanges)
      for (u32 o = r[0]; o < r[1]; o += 4)
        assert(get<f32>(scan + o) == 300.0f + static_cast<f32>(o));
    put<uptr>(scan, 0x1000);  // not a vtable in main
    MemfileSlot not_node{};
    memfile_camera_take(not_node);
    assert(not_node.camera_actions == 0);
    std::memset(scan, 0, kActionBytes);
    svc.reset();
  }
  put_ptr(unit_ok_mem + 0x08, ctrl_ok_mem);
  memfile_camera_take(probe);
  assert(probe.camera_actions == 2);
  put<uptr>(ctrl_ok_mem + 0x1F0, wrong);
  memfile_camera_take(probe);
  assert(probe.camera_actions == 0);

  // Without the holder, the camera is Link's (none here): nothing is taken.
  g_slots.cam_ptr = 0;
  MemfileSlot none{};
  memfile_camera_take(none);
  assert(!none.have_camera && !none.have_component && none.camera_actions == 0);
  std::puts("PASS: camera AI node traversal, node-idx match, scan fallback, plain-float copies, and safety");
}

// --- Test 8: Main.module and WarpMgr through the scene's components (in a fast load) --------------

alignas(16) uptr chain_main_slot;
alignas(16) u8 chain_scene_mgr[0x200], chain_scene[0x80];
alignas(16) uptr chain_components[24];
alignas(16) u8 chain_warp[0xD0];
alignas(16) uptr chain_warp_vt[8], chain_listener_vt[4];
alignas(16) u8 chain_seq[0x100], chain_holders[0x10];
alignas(16) uptr chain_holder_list[1];
alignas(16) u8 chain_holder[0x20], chain_ctrl[0x180];
alignas(16) uptr chain_defs[2];
alignas(16) u8 chain_def_other[0x18], chain_def_main[0x18];
alignas(16) u8 chain_other_file[0x40], chain_main_file[11395 + 5];
int chain_warp_changed;
void fake_warp_changed(uptr m, const void* bits) noexcept {
  assert(m == reinterpret_cast<uptr>(chain_warp));
  for (int i = 0; i < 0x20; i++)
    assert(static_cast<const u8*>(bits)[i] == 0);
  chain_warp_changed++;
}

constexpr std::array<u8, 0x40> kMainAinbHead = {
    0x41, 0x49, 0x42, 0x20, 0x08, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
    0x24, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0xfc, 0x08, 0x00, 0x00, 0x60, 0x27, 0x00, 0x00, 0x5c, 0x27, 0x00, 0x00, 0x58, 0x22, 0x00, 0x00,
    0x6c, 0x26, 0x00, 0x00, 0x98, 0x24, 0x00, 0x00, 0x6c, 0x26, 0x00, 0x00, 0x58, 0x22, 0x00, 0x00,
};
constexpr std::array<u8, 12> kMainAinbResetPlug = {0x0f, 0, 0, 0, 0x07, 0, 0, 0, 0x04, 0, 0, 0};
constexpr u32 MAIN_AINB_RESET_TO = 0x1204;

void setup_scene_chain() {
  set_req(g_build.scene_mgr_ptr, off_of(&chain_main_slot));
  set_req(g_build.vt_warp_mgr, off_of(chain_warp_vt));
  chain_warp_vt[6] = reinterpret_cast<uptr>(&fake_warp_changed);
  assert(chain_warp_vt[6] - g_main < 0x3C80000u && reinterpret_cast<uptr>(chain_listener_vt) - g_main < 0x5000000u);
  chain_main_slot = reinterpret_cast<uptr>(chain_scene_mgr);
  put_ptr(chain_scene_mgr + 0x1F0, chain_scene);
  put<u32>(chain_scene + 0x50, 23);
  put_ptr(chain_scene + 0x58, chain_components);
  std::memset(chain_components, 0, sizeof chain_components);
  chain_components[0] = reinterpret_cast<uptr>(chain_seq);
  chain_components[22] = reinterpret_cast<uptr>(chain_warp);
  put_ptr(chain_warp, chain_warp_vt);
  put_ptr(chain_warp + 0xB8, chain_listener_vt);
  put_ptr(chain_seq + 0xE8, chain_holders);
  put<u32>(chain_holders, 1);
  put_ptr(chain_holders + 8, chain_holder_list);
  chain_holder_list[0] = reinterpret_cast<uptr>(chain_holder);
  put_ptr(chain_holder + 0x18, chain_ctrl);
  put<u32>(chain_ctrl + 0x168, 2);
  put_ptr(chain_ctrl + 0x170, chain_defs);
  chain_defs[0] = reinterpret_cast<uptr>(chain_def_other);
  chain_defs[1] = reinterpret_cast<uptr>(chain_def_main);
  put_ptr(chain_def_other + 0x10, chain_other_file);
  put_ptr(chain_def_main + 0x10, chain_main_file);
  std::memcpy(chain_other_file, kMainAinbHead.data(), 8);  // the same magic, another file
  std::memset(chain_main_file, 0, sizeof chain_main_file);
  std::memcpy(chain_main_file, kMainAinbHead.data(), kMainAinbHead.size());
  std::memcpy(chain_main_file + MAIN_AINB_RESET_TO, kMainAinbResetPlug.data(), kMainAinbResetPlug.size());
  g_mem.add(&chain_main_slot, sizeof chain_main_slot, false);
  g_mem.add(chain_warp_vt, sizeof chain_warp_vt, false);
  g_mem.add(chain_listener_vt, sizeof chain_listener_vt, false);
  for (const auto& [p, n] : std::initializer_list<std::pair<const void*, usize>>{
           {chain_scene_mgr, sizeof chain_scene_mgr}, {chain_scene, sizeof chain_scene},
           {chain_components, sizeof chain_components}, {chain_warp, sizeof chain_warp},
           {chain_seq, sizeof chain_seq}, {chain_holders, sizeof chain_holders},
           {chain_holder_list, sizeof chain_holder_list}, {chain_holder, sizeof chain_holder},
           {chain_ctrl, sizeof chain_ctrl}, {chain_defs, sizeof chain_defs},
           {chain_def_other, sizeof chain_def_other}, {chain_def_main, sizeof chain_def_main},
           {chain_other_file, sizeof chain_other_file}, {chain_main_file, sizeof chain_main_file}})
    g_mem.add(p, n);
}

// One fast load of slot 0, from the request to idle.
void fast_load_slot0() {
  assert(mf().load_slot(0) && phase() == kFastWaitGd);
  complete_mock_load(true);
  for (int i = 0; i < 80 && phase() != kIdle; i++) {
    frame();
    if (phase() == kFastWaitReset)
      set_bool(F_REQ_RESET_GIMMICK, false);
  }
  assert(phase() == kIdle);
}

void test_scene_chains() {
  init_env();
  setup_scene_chain();
  assert(mf().save_slot(0));
  complete_mock_save(kGdSaveMagic, 128, "SCENE");
  frame();

  // A fast load: Main.module patched before ResetGimmick (the decoy passed over), WarpMgr told
  // GameData changed after it.
  chain_warp_changed = 0;
  fast_load_slot0();
  assert(chain_main_file[MAIN_AINB_RESET_TO] == 23 && chain_warp_changed == 1);
  fast_load_slot0();  // again: harmless
  assert(chain_main_file[MAIN_AINB_RESET_TO] == 23 && chain_warp_changed == 2);

  // A plug that isn't the expected transition is left alone.
  chain_main_file[MAIN_AINB_RESET_TO] = 15;
  chain_main_file[MAIN_AINB_RESET_TO + 4] = 8;
  fast_load_slot0();
  assert(chain_main_file[MAIN_AINB_RESET_TO] == 15);
  chain_main_file[MAIN_AINB_RESET_TO + 4] = 7;

  // Not a WarpMgr there (no listener), or too few components: nothing.
  put_ptr(chain_warp + 0xB8, nullptr);
  fast_load_slot0();
  assert(chain_warp_changed == 3 - 0 && chain_main_file[MAIN_AINB_RESET_TO] == 23);
  put_ptr(chain_warp + 0xB8, chain_listener_vt);
  put<u32>(chain_scene + 0x50, 22);
  fast_load_slot0();
  assert(chain_warp_changed == 3);
  put<u32>(chain_scene + 0x50, 23);

  // An unknown build (no scene manager) finds nothing and doesn't crash.
  set_req(g_build.scene_mgr_ptr, 0);
  chain_main_file[MAIN_AINB_RESET_TO] = 15;
  fast_load_slot0();
  assert(chain_main_file[MAIN_AINB_RESET_TO] == 15 && chain_warp_changed == 3);
  std::puts("PASS: WarpMgr and Main.module through the scene's components, decoy file, refusals");
}

// --- Test 14: the pool, in-place shrinking, fallback promotion, errors, import keeping its slot -----

void test_bss_pool_and_error_reporting() {
  init_env();
  auto& pool = mf().pool();
  const usize full_free = pool.free_bytes();

  // A 2 MiB descriptor buffer is allocated in the pool and shrunk in place to what was written.
  put<u32>(gd_desc0_mem + GD_DESC_BUF_SIZE, 2u << 20);
  assert(mf().save_slot(0) && phase() == kSavingWait);
  u8* staged = last_req_save_buf;
  assert(pool.owns(staged));
  complete_mock_save(kGdSaveMagic, 256, "SHRUNK_V1");
  frame();
  assert(phase() == kIdle && mf().slot(0).occupied && mf().slot(0).save_buf.data() == staged);
  assert(mf().slot(0).save_buf.size() == 256 && std::strcmp(save_tag(0), "SHRUNK_V1") == 0);
  assert(full_free - pool.free_bytes() < 4096u);

  // An unreadable session table says game data, not memory.
  set_type_count(T_BOOL, 0);
  clear_notices();
  assert(!mf().save_slot(1) && noticed("can't save a memfile: game data not readable"));
  set_type_count(T_BOOL, 9);

  // Pool nearly full: the 2 MiB buffer falls back to the heap, then the 1 MiB snapshot is moved
  // back into the pool by reclaiming the slot it replaces.
  mf().clear_slot(0);
  assert(pool.free_bytes() == full_free);
  assert(mf().save_slot(0));
  complete_mock_save(kGdSaveMagic, 1u << 20, "BIG_V1");
  frame();
  assert(phase() == kIdle && pool.owns(mf().slot(0).save_buf.data()) && mf().slot(0).save_buf.size() == (1u << 20));
  void* pin = pool.alloc(kMemfilePoolSize - (1u << 20) - (512u << 10));
  assert(pin && pool.owns(pin) && pool.free_bytes() < (1u << 20));
  assert(mf().save_slot(0) && phase() == kSavingWait);
  assert(!pool.owns(last_req_save_buf));
  complete_mock_save(kGdSaveMagic, 1u << 20, "BIG_V2");
  frame();
  assert(phase() == kIdle && mf().slot(0).occupied && mf().slot(0).save_buf.size() == (1u << 20));
  assert(pool.owns(mf().slot(0).save_buf.data()) && std::strcmp(save_tag(0), "BIG_V2") == 0);

  // Import into the slot whose own 1 MiB makes room.
  test::FakeFileSystem fs;
  (void)fs.mount();
  assert(mf().export_named(0, "big", fs) && mf().list_files(fs) == 1);
  assert(mf().import_listed(0, 0, fs) && mf().slot(0).occupied && std::strcmp(save_tag(0), "BIG_V2") == 0);

  pool.free(pin);
  for (usize i = 0; i < kMemfileSlots; i++)
    mf().clear_slot(i);
  assert(pool.free_bytes() == full_free);
  std::puts("PASS: pool, in-place save_buf shrinking, fallback promotion, errors");
}

// Use the same mock GameDataMgr to exercise the actual menu callbacks without loading a file.
void test_banc_storage() {
  init_env();
  constexpr u32 room = 0x050249D2, fade = 0x9B2BA99B, control = 0x8C1BBE2F;
  constexpr u32 pos = 0x52046B85, rot = 0x1662143E;
  set_type_count(T_INT, 5);
  add_entry(T_INT, 4, room, -1);
  std::memset(tbl_enum, 0, sizeof tbl_enum);
  set_type_count(T_ENUM, 2);
  add_entry(T_ENUM, 0, fade, -1);
  add_entry(T_ENUM, 1, control, -1);
  put<u32>(value_of(T_ENUM, control), "Idle"_mmh3);
  set_type_count(T_VEC3, 4);
  add_entry(T_VEC3, 2, pos, -1);
  add_entry(T_VEC3, 3, rot, -1);
  for (const auto h : {pos, rot})
    put<Vec3>(value_of(T_VEC3, h), {1, 2, 3});

  auto& menu = app::menu_system();
  menu.reset();
  app::MenuBuilder root(menu, menu.root_page());
  app::for_each_feature([&](app::Feature& f) { f.on_menu(root); });
  menu.finalize_pages();
  menu.set_open(true);
  auto row = [&](u16 page, std::string_view label) -> const app::MenuItem& {
    for (const auto& item : menu.page(page)->items)
      if (item.label == label)
        return item;
    assert(false && "missing menu item");
    std::abort();
  };
  auto sub = [&](u16 page, std::string_view label) {
    return std::get<app::SubmenuData>(row(page, label).data).target_page;
  };
  auto press = [&](u16 page, std::string_view label) {
    std::get<app::ActionData>(row(page, label).data).fn();
  };
  const auto warps = sub(menu.root_page(), "warps");
  const auto banc = sub(warps, "banc storage");
  const auto adult = sub(banc, "overworld (adult)");
  const auto normal = sub(sub(sub(warps, "places"), "overworld (adult)"), "graveyard");
  assert(std::holds_alternative<app::ActionData>(row(normal, "from playing nocturne of shadow").data));
  // Each category reuses the same spawn page. Count all the entries, even those omitted from places.
  int maps = 0, starts = 0;
  for (const auto& category : menu.page(banc)->items) {
    const auto* page = std::get_if<app::SubmenuData>(&category.data);
    if (!page)
      continue;
    for (const auto& map : menu.page(page->target_page)->items) {
      if (const auto* open = std::get_if<app::ActionData>(&map.data)) {
        menu.goto_page(page->target_page);
        open->fn();
        ++maps;
        for (const auto& item : menu.page(menu.current_page())->items)
          starts += std::holds_alternative<app::ActionData>(item.data);
      }
    }
  }
  assert(maps == 80 && starts == 336);
  menu.goto_page(adult);
  press(adult, "graveyard");
  const auto spawns = menu.current_page();
  assert(std::string_view(str_of(GD_STR_NEXT_MAP)).empty());
  press(spawns, "ShadowNocturne");
  for (int i = 0; i < 600; ++i)
    warp_feature().on_frame(false);
  assert(menu.is_open() && !warp_feature().pending() && warp_feature().last_target_map().empty());
  assert(req_load_calls == 0 && warp_silent_calls == 0 && teleport_calls == 0);
  assert(std::string_view(str_of(GD_STR_MAP)) == "HyruleField_Adult");
  assert(std::string_view(str_of(GD_STR_NEXT_MAP)) == "Graveyard_Adult");
  assert(std::string_view(str_of(GD_STR_SPAWN)) == "ShadowNocturne");
  assert(std::string_view(str_of(GD_STR_EVENT)) == "ShadowTemple_Warp_Graveyard");
  assert(std::string_view(str_of(GD_STR_STARTER)).empty());
  assert(get_int(room) == -1 && get<u32>(value_of(T_ENUM, fade)) == "WhiteFade"_mmh3);
  assert(get<u32>(value_of(T_ENUM, control)) == "ChangeBancOnEvent"_mmh3);
  for (const auto h : {pos, rot})
    assert(get<Vec3>(value_of(T_VEC3, h)).len_sq() == 0);
  FixedString<128> status;
  auto sink = status.sink();
  std::get<app::DynamicValueData>(menu.page(spawns)->items.back().data).format(sink);
  assert(status.view().contains("Graveyard_Adult / ShadowNocturne"));

  press(spawns, "GraveYard_ShadowTempleSide");
  assert(std::string_view(str_of(GD_STR_STARTER)) == "GraveYard_ShadowTempleSide");
  assert(std::string_view(str_of(GD_STR_EVENT)) == "Dm_SY_BancChangeArrive_ShadowTemple_01");
  assert(get<u32>(value_of(T_ENUM, fade)) == "BlackFade"_mmh3);
  const auto child = sub(banc, "overworld (child)");
  menu.goto_page(child);
  press(child, "graveyard");
  press(menu.current_page(), "ShadowNocturne");
  assert(std::string_view(str_of(GD_STR_NEXT_MAP)) == "Graveyard_Child");
  assert(std::string_view(str_of(GD_STR_STARTER)).empty());
  assert(std::string_view(str_of(GD_STR_EVENT)) == "OcarinaWarp_Arrive");
  press(banc, "clear reservation");
  for (const auto h : {GD_STR_NEXT_MAP, GD_STR_SPAWN, GD_STR_EVENT, GD_STR_STARTER})
    assert(std::string_view(str_of(h)).empty());
  assert(get<u32>(value_of(T_ENUM, control)) == "Idle"_mmh3);
  assert(!warp_feature().pending());
  put<u32>(value_of(T_ENUM, control), "ResetGimmick"_mmh3);
  press(spawns, "ShadowNocturne");
  assert(std::string_view(str_of(GD_STR_NEXT_MAP)).empty());
  assert(get<u32>(value_of(T_ENUM, control)) == "ResetGimmick"_mmh3);
  std::puts("PASS: Banc Storage reserves only, selects the exit starter and clears");
}

}  // namespace

int main() {
  H_SESSION_INT = memfilefields[0].hash;
  H_SESSION_BOOL = memfilefields[1].hash;
  H_SESSION_STR = memfilefields[2].hash;
  H_SESSION_UINT = memfilefields[3].hash;
  test_async_save_and_staging();
  test_full_reload_no_early_corruption();
  test_full_reload_happy_path();
  test_fast_same_map_reset_gimmick();
  test_camera_ai_chain();
  test_scene_chains();
  test_bss_pool_and_error_reporting();
  test_banc_storage();
  std::printf("test_memfile_core: all checks passed\n");
  return 0;
}

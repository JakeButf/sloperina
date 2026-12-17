#include "features/scene/warp.hpp"

#include <algorithm>
#include <array>

#include "app/lang.hpp"
#include "app/remote_args.hpp"
#include "app/settings.hpp"
#include "app/ui/builder.hpp"
#include "app/ui/menu.hpp"
#include "core/string.hpp"
#include "features/link/age.hpp"
#include "game/events.hpp"
#include "game/gamedata.hpp"
#include "game/generated/data.h"
#include "game/link.hpp"
#include "platform/log.hpp"
#include "render/ui_frame.hpp"

namespace gz::features {

namespace {

constexpr std::string_view kStandardArrival = "Dm_SY_BancChangeArrive";
constexpr std::string_view kNoStarterArrival = "OcarinaWarp_Arrive";
constexpr u32 kWarpTimeoutFrames = 300 * kGameFps;    // how long an armed fallback waits for an exit
constexpr u32 kRequestTimeoutFrames = 3 * kGameFps;   // the event reserves the map within this

bool is_dungeon_map(std::string_view map_name) noexcept {
  for (int i = 0; i < data_n_warp_maps; ++i) {
    if (data_warp_maps[i].dungeon && map_name == data_warp_maps[i].name)
      return true;
  }
  return false;
}

const spawn_t* find_spawn(std::string_view map, std::string_view spawn) noexcept {
  for (const warp_map_t& m : game::data::warp_maps()) {
    if (map != m.name)
      continue;
    for (const spawn_t& s : game::data::spawns_for(m))
      if (spawn == s.pos)
        return &s;
  }
  return nullptr;
}

// Whether the warp list names map. The remote verb warps only there: a name the game has no map
// for, handed to the warp event, crashes the game once it loads.
bool is_listed_map(std::string_view map) noexcept {
  return std::ranges::any_of(game::data::warp_maps(), [&](const warp_map_t& m) { return map == m.name; });
}

void trigger_spawn_warp(int map_idx, int spawn_idx) noexcept {
  if (map_idx < 0 || map_idx >= data_n_warp_maps || spawn_idx < 0 || spawn_idx >= data_n_spawns)
    return;
  const auto& m = data_warp_maps[map_idx];
  const auto& s = data_spawns[spawn_idx];
  render::post_noticef("warp to %s", static_cast<const char*>(m.label));
  age_feature().prepare_warp();
  (void)g_warp.start_warp(m.name, s.pos, s.starter != 0,
                          s.event ? std::string_view(s.event) : std::string_view{}, false);
  app::menu_system().set_open(false);
}

bool set_str(u32 hash, std::string_view value) noexcept {
  auto gd = game::active_gamedata();
  return gd.has_value() && gd->set_str(hash, value);
}

// ReserveBancChange nodes 9, 14 and 16 hash the names. ChangeBancOnEvent is choice 3 in
// gamedata_fields.json, but GameData stores the hash, not that choice number.
constexpr u32 kChangeBanc = "ChangeBancOnEvent"_mmh3;
constexpr u32 kIdle = "Idle"_mmh3;

// No warp target, age override, event request or frame work. Leave consumption to the game.
bool write_reservation(const game::GameData& gd, const warp_map_t& m, const spawn_t& s,
                       std::string_view event) noexcept {
  using namespace game::field;
  const auto control = gd.get(kControlInEvent);
  if (!control || (*control != kIdle && *control != kChangeBanc) ||
      !gd.get(kReservedDungeonRoom) || !gd.get(kBancChangeFade) ||
      !gd.get(kReservedPosition) || !gd.get(kReservedCancelSleepRot) ||
      !gd.str_addr(kReservedNextMap) || !gd.str_addr(kReservedSpawn) ||
      !gd.str_addr(kReservedEvent) || !gd.str_addr(kReservedStarter))
    return false;

  // Only exit actors share the start point's name (spawn_starters.json). The third
  // column of warps.json is a description.
  const std::string_view starter = s.starter ? std::string_view(s.pos) : "";
  const u32 fade = s.starter ? "BlackFade"_mmh3 : "WhiteFade"_mmh3;
  if (!gd.set(kReservedPosition, Vec3{}) || !gd.set(kReservedCancelSleepRot, Vec3{}) ||
      !gd.set(kBancChangeFade, fade) || !gd.set(kReservedSpawn, std::string_view(s.pos)) ||
      !gd.set(kReservedEvent, event) || !gd.set(kReservedStarter, starter))
    return false;
  gd.set_int(kReservedDungeonRoom, -1);
  return gd.set(kReservedNextMap, std::string_view(m.name)) && gd.set(kControlInEvent, kChangeBanc);
}

void reserve_spawn(const warp_map_t& m, const spawn_t& s) noexcept {
  const auto gd = game::active_gamedata();
  // The generic exit arrival needs an actor (FINDINGS 5.18). Keep explicit blue warp events.
  const std::string_view event = !s.starter && s.event == kStandardArrival ? kNoStarterArrival : s.event;
  if (g_warp.pending() || !gd || !write_reservation(*gd, m, s, event)) {
    render::post_notice("can't reserve: check game data or cancel pending warp");
    return;
  }
  platform::log_printf("banc storage: reserved %s / %s, event %s, starter %s",
                       static_cast<const char*>(m.name), static_cast<const char*>(s.pos),
                       event.data(), s.starter ? static_cast<const char*>(s.pos) : "");
  render::post_notice("reserved - load a save from the + menu");
}

void clear_reservation() noexcept {
  using namespace game::field;
  const auto gd = game::active_gamedata();
  const auto control = gd ? gd->get(kControlInEvent) : std::nullopt;
  // Undo the dispatch flag too, without resetting an unrelated event's control value.
  if (g_warp.pending() || !gd || !gd->ready() || !control ||
      (*control == kChangeBanc && !gd->set(kControlInEvent, kIdle)) ||
      !gd->set(kReservedNextMap, "") || !gd->set(kReservedSpawn, "") ||
      !gd->set(kReservedEvent, "") || !gd->set(kReservedStarter, "")) {
    render::post_notice("can't clear reservation");
    return;
  }
  platform::log_printf("banc storage: cleared");
  render::post_notice("reservation cleared");
}

void reservation_status(StringSink& out) noexcept {
  const auto gd = game::active_gamedata();
  const auto map = gd ? gd->get(game::field::kReservedNextMap) : std::nullopt;
  if (!map || map->empty()) {
    app::trf(out, "no reservation");
    return;
  }
  const auto spawn = gd->get(game::field::kReservedSpawn);
  app::trf(out, "reserved %s / %s", map->c_str(), spawn ? spawn->c_str() : "?");
}

// Reuse one spawn page for all maps, within the fixed menu page pool.
void open_banc_spawns(u16 page, int m) noexcept {
  auto& menu = app::menu_system();
  menu.rebuild_page(page, [m](app::MenuBuilder& b) noexcept {
    const auto& map = data_warp_maps[m];
    b.heading(map.name);
    auto add = [&](const spawn_t& s) {
      b.action(s.pos, [m, &s]() noexcept { reserve_spawn(data_warp_maps[m], s); });
    };
    for (const auto& s : game::data::spawns_for(map)) {
      const spawn_t* arrival = &s;
      for (int i = 0; i < data_n_banc_extras; ++i) {
        const auto& extra = data_banc_extras[i];
        if (extra.map.off == map.name.off && extra.spawn.pos.off == s.pos.off)
          arrival = &extra.spawn;
      }
      add(*arrival);
    }
    for (int i = 0; i < data_n_banc_extras; ++i) {
      const auto& extra = data_banc_extras[i];
      if (extra.hidden && extra.map.off == map.name.off) {
        add(extra.spawn);
        b.hint("duplicate or missing start point on this map");
      }
    }
    b.back().dynamic_value("", reservation_status).footer_rows(1);
  });
  menu.goto_page(page);
}

}  // namespace

constinit WarpFeature g_warp{};

bool WarpFeature::event_running() const noexcept { return game::event_running(); }

bool WarpFeature::request_event(std::string_view event_name) noexcept {
  return game::request_event(event_name);
}

bool WarpFeature::request_event_from(std::string_view event_name, const Mat34& starter_mtx,
                                     uptr actor) noexcept {
  return game::request_event_from(event_name, starter_mtx, actor);
}

void WarpFeature::format_state(StringSink& out) const noexcept {
  static constexpr std::array<std::string_view, 7> kNames{
      "none", "armed", "done", "skipped (dungeon door)", "cancelled", "timed out", "starting"};
  if (state_ == State::None) {
    out.cat("none");
    return;
  }
  out.cat(kNames[static_cast<usize>(state_)], ": ");
  for (int i = 0; i < data_n_warp_maps; ++i) {
    if (target_.map.view() == data_warp_maps[i].name) {
      out.cat(data_warp_maps[i].label);
      return;
    }
  }
  out.cat(target_.map.view());
}

bool WarpFeature::deadline_passed() const noexcept {
  return static_cast<i32>(game::frame_counter() - deadline_frame_) > 0;
}

std::string_view WarpFeature::arrival_event(const Target& t) const noexcept {
  if (!t.starter)
    return kNoStarterArrival;
  return arrival_cutscenes && !t.event.empty() ? t.event.view() : kStandardArrival;
}

// After the game has reserved our map: what the event's own reservation got wrong for spawns
// without a starter (Dm_SY_BancChangeGo always names the spawn as the starter), or a silent
// arrival (no arrival event or camera).
void WarpFeature::fix_reservation() noexcept {
  if (silent_arrival_) {
    (void)set_str(game::field::kReservedStarter.hash, "");
    (void)set_str(game::field::kReservedEvent.hash, "");
    return;
  }
  if (target_.starter)
    return;
  (void)set_str(game::field::kReservedStarter.hash, "");
  (void)set_str(game::field::kReservedEvent.hash, kNoStarterArrival);
}

// Fallback: clear the reserved map and wait for an exit to fill it in.
void WarpFeature::arm_exit_swap(const Target& t) noexcept {
  if (!set_str(game::field::kReservedNextMap.hash, "")) {
    render::post_notice("can't warp: game data not found");
    return;
  }
  target_ = t;
  state_ = State::Armed;
  deadline_frame_ = game::frame_counter() + kWarpTimeoutFrames;
  platform::log_printf("warp armed: %s / %s", t.map.c_str(), t.spawn.c_str());
  render::post_notice("warp ready: walk through any exit or loading zone");
}

bool WarpFeature::start_warp(std::string_view map, std::string_view spawn, bool has_starter,
                             std::string_view custom_event, bool silent) noexcept {
  Target t{};
  t.map.assign(map);
  t.spawn.assign(spawn);
  if (const spawn_t* listed = find_spawn(map, spawn)) {
    t.starter = listed->starter != 0;
    t.event.assign(listed->event ? std::string_view(listed->event) : kStandardArrival);
  } else {
    t.starter = has_starter;
    t.event.assign(custom_event.empty() ? kStandardArrival : custom_event);
  }
  if (state_ == State::Armed)
    state_ = State::Cancelled;
  silent_arrival_ = silent;
  if (game::request_banc_change(map, spawn, arrival_event(t))) {
    (void)set_str(game::field::kReservedNextMap.hash, "");
    target_ = t;
    state_ = State::Requested;
    deadline_frame_ = game::frame_counter() + kRequestTimeoutFrames;
    platform::log_printf("warp: requested Dm_SY_BancChangeGo to %s / %s%s", t.map.c_str(),
                         t.spawn.c_str(), silent ? " (silent)" : "");
    return true;
  }
  if (silent) {
    silent_arrival_ = false;
    return false;
  }
  platform::log_printf("warp: the game refused the event request; falling back to the next exit");
  arm_exit_swap(t);
  return state_ == State::Armed;
}

void WarpFeature::cancel() noexcept {
  if (state_ == State::Armed || state_ == State::Requested) {
    state_ = State::Cancelled;
    silent_arrival_ = false;
    render::post_notice("warp cancelled");
  } else {
    render::post_notice("no warp armed");
  }
}

// Instant warp: wait for the event's EventReserveBancChange to write our map into
// Sequence_ReservedNextBanc.
void WarpFeature::wait_for_reservation() noexcept {
  auto gd = game::active_gamedata();
  const auto next = gd ? gd->get_str(game::field::kReservedNextMap.hash) : std::nullopt;
  if (next && next->view() == target_.map.view()) {
    fix_reservation();
    state_ = State::Done;
    platform::log_printf("warp: the game reserved %s%s", next->c_str(),
                         silent_arrival_     ? " (silent arrival)"
                         : target_.starter ? ""
                                           : " (no starter: warp-song arrival)");
    silent_arrival_ = false;
  } else if (deadline_passed()) {
    if (silent_arrival_) {
      silent_arrival_ = false;
      state_ = State::TimedOut;
      platform::log_printf("warp: silent reservation timed out");
    } else {
      platform::log_printf("warp: the event didn't start; falling back to the next exit");
      const Target t = target_;
      arm_exit_swap(t);
      if (state_ == State::Requested) {  // not armed (no game data): given up, once
        state_ = State::TimedOut;
        platform::log_printf("warp: timed out");
      }
    }
  }
}

// Fallback: once Link takes an exit (the game fills the next map in), put our destination there.
// Exits into a dungeon are left alone: swapping the map under their door transition left the
// screen black for good.
void WarpFeature::swap_exit_destination() noexcept {
  if (deadline_passed()) {
    state_ = State::TimedOut;
    render::post_notice("warp timed out");
    return;
  }
  auto gd = game::active_gamedata();
  const auto next = gd ? gd->get_str(game::field::kReservedNextMap.hash) : std::nullopt;
  if (!next || next->empty())
    return;
  if (is_dungeon_map(next->view())) {
    state_ = State::Skipped;
    platform::log_printf("warp skipped: the exit leads into %s", next->c_str());
    render::post_notice("warp skipped: that exit is a dungeon door; warp again from there");
    return;
  }
  const FixedString<64> was = *next;
  (void)set_str(game::field::kReservedNextMap.hash, target_.map.view());
  (void)set_str(game::field::kReservedSpawn.hash, target_.spawn.view());
  (void)set_str(game::field::kReservedStarter.hash,
                target_.starter ? target_.spawn.view() : std::string_view{});
  (void)set_str(game::field::kReservedEvent.hash, arrival_event(target_));
  state_ = State::Done;
  platform::log_printf("warp: %s replaced by %s / %s", was.c_str(), target_.map.c_str(),
                       target_.spawn.c_str());
}

void WarpFeature::on_frame(bool /*menu_open*/) noexcept {
  if (state_ == State::Requested)
    wait_for_reservation();
  else if (state_ == State::Armed)
    swap_exit_destination();
}

void WarpFeature::on_menu(app::MenuBuilder& root) noexcept {
  root.submenu("warps", [&](app::MenuBuilder& sub) {
    auto picker = [](app::MenuBuilder& places, u16 banc_page = app::kNoMenuPage) {
      for (int cat = 0; cat < WC_COUNT; ++cat) {
        bool has_maps = false;
        for (int m = 0; m < data_n_warp_maps && !has_maps; ++m)
          has_maps = data_warp_maps[m].category == cat;
        if (!has_maps)
          continue;
        places.submenu(data_warp_categories[cat], [&](app::MenuBuilder& cat_menu) {
          for (int m = 0; m < data_n_warp_maps; ++m) {
            if (data_warp_maps[m].category != cat)
              continue;
            const auto& wm = data_warp_maps[m];
            if (banc_page != app::kNoMenuPage) {
              cat_menu.action(wm.label, [banc_page, m]() noexcept { open_banc_spawns(banc_page, m); });
              continue;
            }
            cat_menu.submenu(wm.label, [&](app::MenuBuilder& sp_menu) {
              for (int k = 0; k < wm.n; ++k) {
                const int si = wm.first + k;
                sp_menu.action(data_spawns[si].label,
                               [m, si]() noexcept { trigger_spawn_warp(m, si); });
              }
            });
          }
        });
      }
    };
    sub.submenu("places", picker);
    if (const auto page = app::menu_system().create_page("reserve spawn")) {
      sub.submenu("banc storage", [&](app::MenuBuilder& banc) {
        picker(banc, *page);
        banc.action("clear reservation", clear_reservation)
            .back()
            .dynamic_value("", reservation_status)
            .label("after reserving, load a save from the + menu");
      }).hint("reserve a destination without starting a warp");
    }
  });
}

void WarpFeature::on_settings(app::SettingsVisitor& v) noexcept {
  v.visit("arrival_cutscenes", arrival_cutscenes);
}

bool WarpFeature::remote_warp(std::string_view args, StringSink& out) noexcept {
  if (iequals(args, "cancel")) {
    cancel();
    out.cat("warp cancelled\n");
    return true;
  }
  if (iequals(args, "status")) {
    format_state(out);
    out.cat("\n");
    return true;
  }
  const usize sp = args.find(' ');
  if (sp == std::string_view::npos) {
    out.cat("err: warp <map> <spawn>\n");
    return true;
  }
  const std::string_view map = sv_slice(args, 0, sp);
  const std::string_view spawn = trim_ascii(sv_slice(args, sp + 1));
  if (!is_listed_map(map))
    return app::reply_printf(out, false, "warp: %.*s isn't a map of the warp list", app::pf_len(map), map.data());
  age_feature().prepare_warp();
  if (!start_warp(map, spawn, true, {}, false))
    return app::reply_err(out, "warp ", map, " ", spawn, ": not started (game data not found)");
  // The game refused the warp's event: it waits for an exit instead.
  out.cat("warp ", map, " ", spawn, requested() ? "\n" : " armed: the next exit Link takes leads there\n");
  return true;
}

std::span<const app::FeatureVerb> WarpFeature::remote_verbs() const noexcept {
  static constexpr std::array kVerbs{app::feature_verb("warp", &WarpFeature::remote_warp)};
  return kVerbs;
}

}  // namespace gz::features

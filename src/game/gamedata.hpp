#pragma once

#include <optional>
#include <string_view>
#include <type_traits>

#include "core/hash.hpp"
#include "core/math.hpp"
#include "core/string.hpp"
#include "core/types.hpp"
#include "game/build_info.hpp"
#include "platform/memory.hpp"

namespace gz::game {

inline constexpr u32 kGdVec3Type = 0x3C8u;
inline constexpr u32 kGdVec3Stride = 0x40u;
inline constexpr u32 kGdVec3ValOff = 0x24u;

enum class GdKind : u8 {
  Int = 0,
  Bool = 1,
  Float = 2,
  Enum = 3,
  String64 = 4,
  Vec3 = 5,
};

template <typename T>
struct GdTraits;

template <>
struct GdTraits<i32> { static constexpr GdKind kind = GdKind::Int; };
template <>
struct GdTraits<bool> { static constexpr GdKind kind = GdKind::Bool; };
template <>
struct GdTraits<f32> { static constexpr GdKind kind = GdKind::Float; };
template <>
struct GdTraits<u32> { static constexpr GdKind kind = GdKind::Enum; };
template <>
struct GdTraits<FixedString<64>> { static constexpr GdKind kind = GdKind::String64; };
template <>
struct GdTraits<Vec3> { static constexpr GdKind kind = GdKind::Vec3; };

// Strongly typed GameData field handle: prevents type/hash mismatches at compile time.
template <typename T>
  requires requires { GdTraits<T>::kind; }
struct GdField {
  using ValueType = T;
  u32 hash;

  constexpr explicit GdField(u32 h) noexcept : hash(h) {}
  consteval explicit GdField(std::string_view name) noexcept : hash(murmur3(name)) {}
  constexpr operator u32() const noexcept { return hash; }
};

// Compile-time GameData field hashes (zero runtime cost, impossible to mistype).
namespace field {
inline constexpr GdField<i32> kRupees{"PlayerStatus.CurrentRupee"};
inline constexpr GdField<i32> kWalletCap{0xE0010A50u};
inline constexpr GdField<i32> kMagic{"PlayerStatus.MP"};
inline constexpr GdField<i32> kMagicCap{0x12D63A97u};
inline constexpr GdField<FixedString<64>> kCurrentMap{"Sequence_CurrentBanc"};
inline constexpr GdField<FixedString<64>> kReservedEvent{0xA242CCC2u};
inline constexpr GdField<FixedString<64>> kReservedStarter{0x3AD1FD51u};
inline constexpr GdField<FixedString<64>> kReservedNextMap{0xEE27BF71u};
inline constexpr GdField<FixedString<64>> kReservedSpawn{0x0B570AB2u};
inline constexpr GdField<Vec3> kReservedPosition{"Sequence_ReservedNextPosition"};
inline constexpr GdField<Vec3> kReservedCancelSleepRot{"Sequence_ReservedNextCancelSleepRot"};
inline constexpr GdField<i32> kReservedDungeonRoom{"Sequence_ReservedDungeonRoomID"};
inline constexpr GdField<u32> kBancChangeFade{"Sequence_BancChangeFadePattern"};
inline constexpr GdField<u32> kControlInEvent{"Sequence_ControlInEvent"};
inline constexpr GdField<bool> kIsLoadingBanc{"Sequence_IsLoadingBanc"};
inline constexpr GdField<bool> kIsChildhood{"Sequence_IsChildhood"};
inline constexpr GdField<FixedString<64>> kEquipWeapon{0xA95A3521u};
inline constexpr GdField<FixedString<64>> kEquipShield{0xEE463235u};
inline constexpr GdField<FixedString<64>> kEquipTunic{0x008D7F0Cu};
inline constexpr GdField<FixedString<64>> kEquipBoots{0xD107A85Du};
inline constexpr GdField<FixedString<64>> kEquipArrow{0x3615E379u};
inline constexpr GdField<FixedString<64>> kEquipOcarina{0xB72CD3FCu};
}  // namespace field

struct GdTypeEntry {
  uptr vtable;
  u32 count;
  u32 pad_0c;
  uptr objects;
  uptr table;
  u32 pad_20;
  u32 table_size;
};

// Typed, safe-memory facade over OoT Switch 2's GameDataMgr (host-testable via IMemory).
class GameData {
 public:
  constexpr GameData(platform::IMemory& mem, uptr main_base, const BuildOffsets& build) noexcept
      : mem_(mem), main_(main_base), build_(build) {}

  uptr manager() const noexcept;
  bool ready() const noexcept;

  // Strongly typed generic accessors using GdField<T>.
  template <typename T>
  std::optional<T> get(GdField<T> f) const noexcept {
    if constexpr (std::is_same_v<T, i32>)
      return get_int(f.hash);
    else if constexpr (std::is_same_v<T, bool>)
      return get_bool(f.hash);
    else if constexpr (std::is_same_v<T, f32>)
      return get_float(f.hash);
    else if constexpr (std::is_same_v<T, u32>)
      return get_enum(f.hash);
    else if constexpr (std::is_same_v<T, FixedString<64>>)
      return get_str(f.hash);
    else if constexpr (std::is_same_v<T, Vec3>)
      return get_vec3(f.hash);
  }

  template <typename T>
  bool set(GdField<T> f, const T& value) const noexcept {
    if constexpr (std::is_same_v<T, i32>) {
      set_int(f.hash, value);
      return true;
    } else if constexpr (std::is_same_v<T, bool>) {
      return set_bool(f.hash, value);
    } else if constexpr (std::is_same_v<T, f32>) {
      return set_float(f.hash, value);
    } else if constexpr (std::is_same_v<T, u32>) {
      return set_enum(f.hash, value);
    } else if constexpr (std::is_same_v<T, FixedString<64>>) {
      return set_str(f.hash, value.view());
    } else if constexpr (std::is_same_v<T, Vec3>) {
      return set_vec3(f.hash, value);
    }
  }

  bool set(GdField<FixedString<64>> f, std::string_view value) const noexcept {
    return set_str(f.hash, value);
  }

  std::optional<i32> get_int(u32 hash) const noexcept;
  bool poke_int(u32 hash, i32 value) const noexcept;
  void set_int(u32 hash, i32 value) const noexcept;

  std::optional<bool> get_bool(u32 hash) const noexcept;
  bool set_bool(u32 hash, bool value) const noexcept;

  std::optional<f32> get_float(u32 hash) const noexcept;
  bool set_float(u32 hash, f32 value) const noexcept;

  std::optional<u32> get_enum(u32 hash) const noexcept;
  bool set_enum(u32 hash, u32 value) const noexcept;

  std::optional<FixedString<64>> get_str(u32 hash) const noexcept;
  // Where a String64 field's text is (for a memory watch on it).
  std::optional<uptr> str_addr(u32 hash) const noexcept;
  bool set_str(u32 hash, std::string_view value) const noexcept;
  // Sets a 16-byte string field through the game's own setter (NUL-terminated `value`).
  bool set_str16(u32 hash, const char* value) const noexcept;

  std::optional<Vec3> get_vec3(u32 hash) const noexcept;
  bool set_vec3(u32 hash, const Vec3& value) const noexcept;

  // A kind's objects: their size, and where the value is in each.
  struct Layout {
    u32 stride;
    u32 value_off;
  };
  static Layout layout(GdKind kind) noexcept;
  // The text of String64 object `index` of `strings` (the String64 type).
  std::optional<FixedString<64>> get_str_index(const GdTypeEntry& strings, u32 index) const noexcept;

  std::optional<GdTypeEntry> read_type(GdKind kind) const noexcept;
  std::optional<GdTypeEntry> read_type_at(u32 mgr_offset) const noexcept;
  std::optional<u32> lookup_index(const GdTypeEntry& t, u32 hash) const noexcept;

  // Game pause & menu screen state queries.
  bool game_paused(bool* is_pause = nullptr, i32* pause_requests = nullptr) const noexcept;
  // The pause screen opening (Sequence_IsPreGamePause, or Sequence_PreGamePauseRequestCount > 0).
  bool game_pausing() const noexcept;
  bool game_menu_screen() const noexcept;
  std::string_view menu_screen_name() const noexcept;

 private:
  std::optional<uptr> value_addr(GdKind kind, u32 hash) const noexcept;
  template <typename T>
  std::optional<T> read_value(GdKind kind, u32 hash) const noexcept;
  // Writes `value` and the shadow copy the game keeps right after it (at + sizeof(T)).
  template <typename T>
  bool write_shadowed(GdKind kind, u32 hash, const T& value) const noexcept;
  std::optional<uptr> string_text(uptr field) const noexcept;
  std::optional<FixedString<64>> read_string_at(uptr field) const noexcept;

  platform::IMemory& mem_;
  uptr main_;
  const BuildOffsets& build_;
};

// Convenience accessor for the active runtime GameData on Switch 2.
std::optional<GameData> active_gamedata() noexcept;

// Sequence_CurrentBanc: the loaded map's name ("" while unknown).
FixedString<64> current_map() noexcept;

}  // namespace gz::game

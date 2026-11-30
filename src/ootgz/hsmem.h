/* Experimental memfile snapshot of the hookshot's manager and state machine.
 * No process pointers are stored. See docs/HOOKSHOT_MEMFILES.txt. */
#ifndef HSMEM_H
#define HSMEM_H
#include <stdbool.h>
#include <stdint.h>

#define HSMEM_VERSION 4u
#define HSMEM_RECORDS 8
#define HSMEM_STATES 6
typedef struct {
  uint64_t instance_id;
  uint32_t runtime_id;
  uint16_t flags;
  uint8_t kind, reserved; /* 0 empty, 1 Link, 2 this hook, 3 Banc, 4 session actor */
  char name[96];
} hsmem_ref_t;
typedef struct {
  uint32_t vtable;
  uint8_t data[0xF8]; /* only the explicitly selected scalar ranges are populated */
} hsmem_state_t;
typedef struct {
  uint32_t key, index, bucket_count;
  uint8_t bucket[0x14]; /* +24..37: selection indices and creation flags */
  uint8_t record[0xF8]; /* +10..13 and +58..F7; pointer fields zero */
  char bone[64];
  uint8_t tracked_storage, have_hook, reserved[2];
  hsmem_ref_t attachment, hit;
  uint32_t component_vtable, current_state;
  uint8_t component_flags[0xC]; /* +20..2B */
  uint8_t component_tail[4];   /* +260..263 */
  float pos[3], rot[9];
  hsmem_state_t states[HSMEM_STATES];
  /* The component owns a separate F8 fallback record at +168. */
  uint8_t cached_record[0xF8];
  char cached_bone[64];
  hsmem_ref_t cached_hook, cached_attachment;
  uint8_t component_vectors[48]; /* +100..117 and +12C..143 */
  uint8_t component_motion[64]; /* +264..2A3: flags, inline transform, mode/timer */
  /* Only an idle query with no collision result is transferable here.
   * Never serialize a physics body ID or a query/list pointer. */
  uint32_t empty_query_vtable;
  float query_origin[3], query_direction[3];
  uint32_t query_reserved;
  /* Separate native Bullet controller. Float payload only; live contact sets,
   * manager links and physics pointers are resolved again on restoration. */
  uint32_t bullet_vtable, body_vtable, bullet_mode;
  uint8_t bullet_enabled, body_suppressed, physics_reserved[2];
  float bullet_motion[36]; /* +4C..DB: current and previous pose/velocities */
} hsmem_record_t;
typedef struct {
  uint32_t version, count;
  hsmem_record_t records[HSMEM_RECORDS];
} hsmem_snapshot_t;
_Static_assert(sizeof(hsmem_ref_t) == 112, "HSHT v4 reference layout");
_Static_assert(sizeof(hsmem_record_t) == 3000, "HSHT v4 record layout");
_Static_assert(sizeof(hsmem_snapshot_t) == 24008, "HSHT v4 snapshot layout");

bool hsmem_capture(hsmem_snapshot_t *out);
/* allow_session_refs must be false after importing a file from disk. */
bool hsmem_restore(const hsmem_snapshot_t *in, bool allow_session_refs);
bool hsmem_valid(const hsmem_snapshot_t *in);
const char *hsmem_error(void);
#endif

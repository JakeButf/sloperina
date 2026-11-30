#include "hsmem.h"
#include "hstrace.h"
#include "hsstore.h"
#include "enemyhp.h"
#include "link.h"
#include "sys.h"
#include "z64hd.h"
#include <string.h>

/* Native record, factory, transition and ActorLink layouts, checked against
 * both supplied images. Do not memcpy complete objects: their headers contain
 * vtables, intrusive links, owner pointers and reference-counted handles. */
static const uint32_t keys[2] = { 0xAD28A0F2u, 0x9472DF51u };
static const uint16_t state_size[6] = { 0x68, 0x58, 0x110, 0x78, 0x90, 0x68 };
static char restored_bone[HSMEM_RECORDS][64], restored_cached_bone[HSMEM_RECORDS][64];
static char last_stage[96];
const char *hsmem_error(void) { return last_stage; }
static void stage(const char *what, uint32_t key, unsigned index)
{ snprintf(last_stage, sizeof(last_stage), "%s (%08x/%u)", what, key, index); }
typedef bool (*bind_actor_t)(uintptr_t, uintptr_t, uint32_t);
typedef bool (*move_actor_t)(uintptr_t, const float *, const float *, bool);
static bool same(const char *a, const char *b)
{ while (*a && *a == *b) { a++; b++; } return *a == *b; }
static bool terminated(const char *s, size_t n)
{ for (size_t i = 0; i < n; i++) if (!s[i]) return true; return false; }

static bool mapped(uintptr_t p, size_t n, bool write)
{ return p && !(p & 7) && sys_mapped(p, n, SYS_PERM_R | (write ? SYS_PERM_W : 0)); }
static uintptr_t ptr(uintptr_t p, unsigned off)
{ return p && sys_mapped(p + off, 8, SYS_PERM_R) ? sys_ptr(p + off) : 0; }
static uint32_t word(uintptr_t p, unsigned off)
{ uint32_t v = 0; if (p) sys_read32(p + off, &v); return v; }
static bool text_at(uintptr_t p, char *out, size_t size)
{
  for (size_t i = 0; i < size; i++) {
    if (!p || !sys_mapped(p + i, 1, SYS_PERM_R)) return false;
    out[i] = *(const char *)(p + i);
    if (!out[i]) return true;
  }
  return false;
}
static uint32_t bind_offset(void)
{
  if (!z64hd_game || !z64hd_game->version) return 0;
  if (same(z64hd_game->version, "1.0.0")) return 0x2ACC80;
  if (same(z64hd_game->version, "1.1.1")) return 0x2BC440;
  return 0;
}
static bool bind_ref(uint32_t fn, uintptr_t handle, uintptr_t actor, uint16_t flags)
{
  /* The native setter returns false for an empty actor even after successfully
   * clearing the old link. Check its resulting identity instead. */
  bool result = MAIN_FN(bind_actor_t, fn)(handle, actor, flags);
  if (!actor) return word(handle, 0x10) == UINT32_MAX;
  return result && word(handle, 0x10) == word(actor, 0x18) && ptr(handle, 8) == ptr(actor, 0x1B0);
}
static uint32_t vtable(uintptr_t p)
{
  uintptr_t v = ptr(p, 0);
  return v >= z64hd_main && v - z64hd_main < 0x6000000u ? (uint32_t)(v - z64hd_main) : 0;
}
static uintptr_t bucket(uint32_t key)
{
  uintptr_t a = ptr(ptr(link_actor(), 0x270), 0x3D8);
  uint32_t n = word(a, 0x2C);
  uintptr_t b = ptr(a, 0x20);
  if (!n || n > 64 || !mapped(b, n * 0x38u, false)) return 0;
  for (uint32_t i = 0; i < n; i++, b += 0x38)
    if (word(b, 0) == key) return b;
  return 0;
}
/* The type-7 flight consumer reads HitCheck key 72CE0D7B via the
 * actor's +338 query table (package0 CFBAD0, 2FEE6B0). Only the verified
 * package0 class is enabled. Its +4C/+58 are the previous query pose;
 * +94 is the query status; +A8..D9 is the last result (D0 body ID).
 * We currently handle only the captured idle, empty-result case, so no body
 * identifier or asynchronous query allocation is transplanted. */
static uintptr_t empty_query_object(uintptr_t actor)
{
  if (!z64hd_game || !same(z64hd_game->version, "1.0.0")) return 0;
  uintptr_t table = ptr(ptr(actor, 0x270), 0x338), rows = ptr(table, 0x20);
  uint32_t count = word(table, 0x2C);
  if (!count || count > 256 || !mapped(rows, count * 16u, false)) return 0;
  for (unsigned i = 0; i < count; i++) {
    if (word(rows + i * 16u, 0) != 0x72CE0D7Bu) continue;
    uintptr_t q = ptr(rows + i * 16u, 8);
    if (mapped(q, 0xDA, true) && vtable(q) == 0x4B06970) return q;
  }
  return 0;
}
static bool query_is_empty(uintptr_t q)
{
  if (!q || *(const uint16_t *)(q + 0x94) != 0 || word(q, 0xD0) != UINT32_MAX) return false;
  for (unsigned off = 0xA8; off < 0xDA; off++)
    if ((off < 0xD0 || off >= 0xD4) && *(const uint8_t *)(q + off)) return false;
  return true;
}

/* Test6: stored Bullet was enabled, registered and producing three contacts.
 * The prior restore left it disabled at its consumed-shot pose. Native update
 * 386C380 clears contacts before sweeping; don't transplant those allocations.
 * These entry points and class are verified only in the package0 build. */
static uintptr_t bullet_object(uintptr_t actor, uintptr_t *body)
{
  *body = 0;
  if (!z64hd_game || !same(z64hd_game->version, "1.0.0")) return 0;
  uintptr_t root = ptr(ptr(ptr(actor, 0x270), 0x50), 0x20);
  uintptr_t table = ptr(root, 0xE0), rows = ptr(table, 0x10);
  uint32_t count = word(table, 8);
  if (!count || count > 64 || !mapped(rows, count * 0x18u, false)) return 0;
  for (unsigned i = 0; i < count; i++) {
    if (word(rows + i*0x18u, 8) != 0x59F6B911u) continue;
    uintptr_t bullet = ptr(rows + i*0x18u, 0), b = ptr(root, 0x190);
    if (!mapped(bullet, 0x138, true) || vtable(bullet) != 0x4BD2270 ||
        !mapped(b, 0x178, true) || !vtable(b) ||
        !mapped(ptr(bullet, 0xF0), 0xA5, true)) return 0;
    *body = b;
    return bullet;
  }
  return 0;
}
static bool suppressed(uintptr_t body)
{
  uintptr_t pending = ptr(body, 0x60);
  if (mapped(pending, 0x108, false) && (ptr(pending, 0x100) & (1u << 19)))
    return (word(pending, 0xF8) & 1) != 0;
  return (ptr(body, 0x70) & (1u << 11)) != 0;
}
static bool bullet_payload_valid(const hsmem_record_t *r)
{
  if (r->physics_reserved[0] || r->physics_reserved[1]) return false;
  if (!r->bullet_vtable)
    return !r->body_vtable && !r->bullet_mode && !r->bullet_enabled && !r->body_suppressed;
  if (!r->have_hook || r->bullet_vtable != 0x4BD2270 || !r->body_vtable ||
      r->bullet_mode != 2 || r->bullet_enabled > 1 || r->body_suppressed > 1) return false;
  for (unsigned i = 0; i < 36; i++) {
    uint32_t bits; memcpy(&bits, &r->bullet_motion[i], 4);
    if ((bits & 0x7F800000u) == 0x7F800000u) return false;
  }
  /* Verified hook controller mode2 has no angular motion. The mode3 angular
   * setter clamps velocities; don't silently normalize an unsupported state. */
  for (unsigned i = 15; i < 18; i++)
    if (r->bullet_motion[i] != 0 || r->bullet_motion[i+18] != 0) return false;
  return true;
}
static bool capture_bullet(uintptr_t actor, hsmem_record_t *r)
{
  uintptr_t body = 0, bullet = bullet_object(actor, &body);
  if (!bullet) return !r->tracked_storage;
  if (word(bullet, 0x48) & ~1u) return !r->tracked_storage;
  r->bullet_vtable = vtable(bullet); r->body_vtable = vtable(body);
  r->bullet_mode = word(bullet, 0xF8);
  r->bullet_enabled = (uint8_t)(word(bullet, 0x48) & 1);
  r->body_suppressed = suppressed(body);
  memcpy(r->bullet_motion, (const void *)(bullet + 0x4C), sizeof(r->bullet_motion));
  return bullet_payload_valid(r);
}
typedef void (*bullet_action_t)(uintptr_t);
typedef void (*bullet_vector_t)(uintptr_t, const float *);
typedef void (*body_suppress_t)(uintptr_t, bool);
static bool restore_bullet(uintptr_t bullet, uintptr_t body, const hsmem_record_t *r)
{
  MAIN_FN(bullet_vector_t, 0x386BB80)(bullet, r->bullet_motion);      /* position */
  MAIN_FN(bullet_vector_t, 0x386BC60)(bullet, r->bullet_motion + 3);  /* matrix */
  MAIN_FN(bullet_vector_t, 0x386BBC0)(bullet, r->bullet_motion + 12); /* velocity */
  MAIN_FN(bullet_vector_t, 0x386BCD0)(bullet, r->bullet_motion + 15); /* angular */
  /* Setters initialize previous=current. Restore only the separately saved
   * previous float block afterwards, never the adjoining pointer fields. */
  memcpy((void *)(bullet + 0x94), r->bullet_motion + 18, 72);
  MAIN_FN(body_suppress_t, 0x1A9C00)(body, r->body_suppressed != 0);
  if (r->bullet_enabled) MAIN_FN(bullet_action_t, 0x386BA20)(bullet);
  const volatile uint8_t *actual = (const volatile uint8_t *)(bullet + 0x4C);
  const uint8_t *expected = (const uint8_t *)r->bullet_motion;
  for (unsigned i = 0; i < sizeof(r->bullet_motion); i++)
    if (actual[i] != expected[i]) return false;
  return (word(bullet, 0x48) & 1) == r->bullet_enabled &&
         suppressed(body) == (r->body_suppressed != 0);
}

/* Weak ActorLink resolution: reject a stale identity instead of following it. */
static uintptr_t linked_actor(uintptr_t h)
{
  if (!mapped(h, 0x18, false)) return 0;
  uint32_t id = word(h, 0x10);
  uintptr_t slot = ptr(h, 8);
  if (id == UINT32_MAX || !mapped(slot, 0x50, false) || word(slot, 0x48) != id) return 0;
  uintptr_t actor = ptr(slot, 0x40);
  return mapped(actor, 0x3E0, false) && word(actor, 0x18) == id && word(actor, 0x2C) < 7 ? actor : 0;
}
static uint64_t instance_id(uintptr_t actor)
{
  uintptr_t pre = ptr(actor, 0x3D8);
  uint64_t id = ptr(pre, 0x88);
  return id == UINT64_MAX || id == UINT32_MAX ? 0 : id;
}
static bool capture_ref(uintptr_t h, uintptr_t hook, hsmem_ref_t *out)
{
  memset(out, 0, sizeof(*out));
  if (!mapped(h, 0x18, false)) return false;
  memcpy(&out->flags, (const void *)(h + 0x16), 2);
  if (word(h, 0x10) == UINT32_MAX) return true;
  uintptr_t a = linked_actor(h);
  if (!a) return false;
  if (a == link_actor()) out->kind = 1;
  else if (a == hook) out->kind = 2;
  else {
    out->instance_id = instance_id(a);
    out->kind = out->instance_id ? 3 : 4;
    out->runtime_id = word(a, 0x18);
    if (!text_at(ptr(a, 0x20), out->name, sizeof(out->name))) return false;
  }
  return true;
}
static bool resolve_ref(const hsmem_ref_t *r, uintptr_t hook, bool session, uintptr_t *out)
{
  *out = 0;
  if (!r->kind) return true;
  if (r->kind == 1) *out = link_actor();
  else if (r->kind == 2) *out = hook;
  else {
    if (r->kind == 4 && !session) return false;
    uintptr_t actors[256];
    int n = actors_named(r->name, actors, 256), matches = 0;
    if (n >= 256) return false; /* no ambiguous/truncated lookup */
    for (int i = 0; i < n; i++) {
      uintptr_t a = actors[i];
      if (!mapped(a, 0x3E0, false) || word(a, 0x2C) >= 7) continue;
      if ((r->kind == 3 && instance_id(a) == r->instance_id) ||
          (r->kind == 4 && word(a, 0x18) == r->runtime_id)) {
        *out = a;
        matches++;
      }
    }
    if (matches != 1) return false;
  }
  uintptr_t slot = ptr(*out, 0x1B0);
  return mapped(slot, 0x50, false) && ptr(slot, 0x40) == *out && word(slot, 0x48) == word(*out, 0x18);
}
/* The hook owns this component. State objects also point back to it, which
 * guards against treating another component or a recycled allocation as one. */
static uintptr_t component(uintptr_t hook)
{
  uintptr_t c = ptr(ptr(hook, 0x270), 0x3D0);
  if (!mapped(c, 0x2A4, true) || ptr(c, 0x18) != hook || word(c, 0xD8) != 7 || !vtable(c)) return 0;
  for (unsigned i = 0; i < 6; i++) {
    uintptr_t s = ptr(c, 0x38 + i * 8);
    if (!mapped(s, state_size[i], true) || ptr(s, 0x18) != hook || ptr(s, 0x48) != c || !vtable(s)) return 0;
  }
  uint32_t active = word(c, 0x24);
  if (active >= 6 || ptr(c, 0x30) != ptr(c, 0x38 + active * 8)) return 0;
  return c;
}
static void state_copy(uint8_t *buffer, uintptr_t s, unsigned index, bool restore)
{
  /* Preserve the live object header, actor, linked-list membership and component.
   * Flight state's cached ActorLink at +F8 is handled separately. */
  unsigned end = index == 2 ? 0xF8 : state_size[index];
  /* +20..40 is scalar collision/response data, initialized by native
   * 1.0.0 main+2FF1B20..2FF1B44. The actor at +18 and component at +48
   * remain live; no intrusive pointers occur in the restored +20..40 block. */
  const unsigned begin[] = { 8, 0x20, 0x50 }, size[] = { 0x10, 0x21, end - 0x50 };
  for (unsigned i = 0; i < 3; i++) {
    if (restore) memcpy((void *)(s + begin[i]), buffer + begin[i], size[i]);
    else memcpy(buffer + begin[i], (const void *)(s + begin[i]), size[i]);
  }
}
bool hsmem_capture(hsmem_snapshot_t *out)
{
  hstrace_take("memfile-capture");
  memset(out, 0, sizeof(*out));
  if (!bind_offset()) return true; /* unsupported game: no HS section */
  out->version = HSMEM_VERSION;
  for (unsigned k = 0; k < 2; k++) {
    uintptr_t b = bucket(keys[k]);
    if (!b) continue;
    uint32_t n = word(b, 8);
    uintptr_t records = ptr(b, 0x10);
    if (n > HSMEM_RECORDS - out->count || (n && !mapped(records, n * 0xF8u, false))) goto bad;
    for (unsigned j = 0; j < n; j++) {
      uintptr_t rec = records + j * 0xF8u;
      hsmem_record_t *r = &out->records[out->count++];
      stage("capture record/bone/attachment", keys[k], j);
      r->key = keys[k]; r->index = j; r->bucket_count = n;
      memcpy(r->bucket, (const void *)(b + 0x24), sizeof(r->bucket));
      memcpy(r->record + 0x10, (const void *)(rec + 0x10), 4);
      memcpy(r->record + 0x58, (const void *)(rec + 0x58), 0xA0);
      if (!text_at(ptr(rec, 0x50), r->bone, sizeof(r->bone))) goto bad;
      uintptr_t hook = linked_actor(rec + 0x20);
      if (!capture_ref(rec + 0x38, hook, &r->attachment)) goto bad;
      r->tracked_storage = hsstore_snapshot_tracked(keys[k]);
      if (!hook) {
        if (word(rec + 0x20, 0x10) != UINT32_MAX) goto bad;
        continue;
      }
      char name[32];
      if (!text_at(ptr(hook, 0x20), name, sizeof(name)) || !same(name, "Shootable_Hook")) goto bad;
      uintptr_t c = component(hook);
      stage("capture hook component/state table", keys[k], j);
      if (!c) goto bad;
      r->have_hook = 1;
      stage("capture native Bullet controller", keys[k], j);
      if (!capture_bullet(hook, r)) goto bad;
      uintptr_t query = empty_query_object(hook);
      if (query_is_empty(query)) {
        r->empty_query_vtable = vtable(query);
        memcpy(r->query_origin, (const void *)(query + 0x4C), 12);
        memcpy(r->query_direction, (const void *)(query + 0x58), 12);
        log_printf("hs memfile: captured idle empty HitCheck for %08x/%u", r->key, j);
      } else if (r->tracked_storage) {
        log_printf("hs memfile: stored hook query not idle/empty; query recovery unavailable for %08x/%u", r->key, j);
      }
      uintptr_t cached = c + 0x168;
      stage("capture component cached record", keys[k], j);
      memcpy(r->cached_record + 0x10, (const void *)(cached + 0x10), 4);
      memcpy(r->cached_record + 0x58, (const void *)(cached + 0x58), 0xA0);
      if (!text_at(ptr(cached, 0x50), r->cached_bone, sizeof(r->cached_bone)) ||
          !capture_ref(cached + 0x20, hook, &r->cached_hook) ||
          !capture_ref(cached + 0x38, hook, &r->cached_attachment)) goto bad;
      memcpy(r->component_vectors, (const void *)(c + 0x100), 24);
      memcpy(r->component_vectors + 24, (const void *)(c + 0x12C), 24);
      memcpy(r->component_motion, (const void *)(c + 0x264), 64);
      r->component_vtable = vtable(c);
      r->current_state = word(c, 0x24);
      memcpy(r->component_flags, (const void *)(c + 0x20), sizeof(r->component_flags));
      memcpy(r->component_tail, (const void *)(c + 0x260), sizeof(r->component_tail));
      memcpy(r->pos, (const void *)(hook + 0x31C), sizeof(r->pos));
      memcpy(r->rot, (const void *)(hook + 0x328), sizeof(r->rot));
      for (unsigned i = 0; i < 6; i++) {
        uintptr_t s = ptr(c, 0x38 + i * 8);
        r->states[i].vtable = vtable(s);
        state_copy(r->states[i].data, s, i, false);
      }
      stage("capture cached hit actor", keys[k], j);
      if (!capture_ref(ptr(c, 0x48) + 0xF8, hook, &r->hit)) goto bad; /* state[2] */
      log_printf("hs memfile: captured %08x/%u state %u, observed %u request %u enabled %u target %u",
                 r->key, j, r->current_state, r->record[0xDE], r->record[0xDF], r->record[0xE0], r->hit.kind);
    }
  }
  return hsmem_valid(out);
bad:
  log_printf("hs memfile: capture failed: %s", last_stage);
  memset(out, 0, sizeof(*out));
  return false;
}
bool hsmem_valid(const hsmem_snapshot_t *in)
{
  if (!in->version) return in->count == 0;
  if (in->version != HSMEM_VERSION || in->count > HSMEM_RECORDS) return false;
  for (unsigned i = 0; i < in->count; i++) {
    const hsmem_record_t *r = &in->records[i];
    if ((r->key != keys[0] && r->key != keys[1]) || !r->bucket_count || r->bucket_count > HSMEM_RECORDS ||
        r->index >= r->bucket_count || r->have_hook > 1 || r->tracked_storage > 1 || r->current_state >= 6 ||
        r->record[0xDE] > 6 || r->record[0xDF] > 6 || r->record[0xE0] > 1 ||
        !terminated(r->bone, sizeof(r->bone))) return false;
    if (r->have_hook && (!terminated(r->cached_bone, sizeof(r->cached_bone)) ||
        r->cached_record[0xDE] > 6 || r->cached_record[0xDF] > 6 || r->cached_record[0xE0] > 1)) return false;
    if (r->query_reserved || (r->empty_query_vtable &&
        (!r->have_hook || r->empty_query_vtable != 0x4B06970))) return false;
    if (!bullet_payload_valid(r)) return false;
    const hsmem_ref_t *refs[] = { &r->attachment, &r->hit, &r->cached_hook, &r->cached_attachment };
    for (unsigned j = 0; j < 4; j++)
      if (refs[j]->kind > 4 || !terminated(refs[j]->name, sizeof(refs[j]->name)) ||
          (refs[j]->kind == 3 && !refs[j]->instance_id)) return false;
    for (unsigned j = 0; j < i; j++)
      if (in->records[j].key == r->key && in->records[j].index == r->index) return false;
  }
  return true;
}
bool hsmem_restore(const hsmem_snapshot_t *in, bool session)
{
  stage("validate snapshot/build", 0, 0);
  if (!hsmem_valid(in)) return false;
  if (!in->version || !in->count) return true;
  uint32_t bind = bind_offset();
  if (!bind) return false;
  struct { uintptr_t b, rec, hook, c, attachment, hit, cached_hook, cached_attachment, query, bullet, body; } live[HSMEM_RECORDS] = { 0 };
  /* Resolve every object before changing any scalar state. Missing actors can
   * arrive on a later frame; the memfile loader retries for a bounded period. */
  for (unsigned i = 0; i < in->count; i++) {
    const hsmem_record_t *r = &in->records[i];
    stage("resolve weapon bucket/record", r->key, r->index);
    uintptr_t b = bucket(r->key), records = ptr(b, 0x10);
    if (!b || word(b, 8) != r->bucket_count || !mapped(b, 0x38, true) ||
        !mapped(records, r->bucket_count * 0xF8u, true)) return false;
    uintptr_t rec = records + r->index * 0xF8u;
    live[i].b = b; live[i].rec = rec; live[i].hook = linked_actor(rec + 0x20);
    if (r->have_hook) {
      stage("resolve hook component/state table", r->key, r->index);
      uintptr_t c = component(live[i].hook);
      if (!c || vtable(c) != r->component_vtable) return false;
      live[i].c = c;
      if (r->bullet_vtable) {
        stage("resolve native Bullet controller", r->key, r->index);
        live[i].bullet = bullet_object(live[i].hook, &live[i].body);
        if (!live[i].bullet || vtable(live[i].body) != r->body_vtable ||
            word(live[i].bullet, 0xF8) != r->bullet_mode ||
            (word(live[i].bullet, 0x48) & ~1u)) return false;
      }
      if (r->empty_query_vtable) {
        stage("resolve saved empty HitCheck", r->key, r->index);
        live[i].query = empty_query_object(live[i].hook);
        if (!live[i].query || vtable(live[i].query) != r->empty_query_vtable) return false;
      }
      for (unsigned j = 0; j < 6; j++)
        if (vtable(ptr(c, 0x38 + j * 8)) != r->states[j].vtable) return false;
    }
    stage("resolve saved target/attachment", r->key, r->index);
    if (r->have_hook && (!resolve_ref(&r->cached_hook, live[i].hook, session, &live[i].cached_hook) ||
        !resolve_ref(&r->cached_attachment, live[i].hook, session, &live[i].cached_attachment))) return false;
    if (!resolve_ref(&r->attachment, live[i].hook, session, &live[i].attachment) ||
        !resolve_ref(&r->hit, live[i].hook, session, &live[i].hit)) return false;
  }
  for (unsigned i = 0; i < in->count; i++) {
    const hsmem_record_t *r = &in->records[i];
    uintptr_t rec = live[i].rec, c = live[i].c, hook = live[i].hook;
    stage("bind restored actor links", r->key, r->index);
    /* Native binding releases/reacquires link bookkeeping; never copy a slot pointer. */
    if (!bind_ref(bind, rec + 0x38, live[i].attachment, r->attachment.flags)) return false;
    if (c && !bind_ref(bind, ptr(c, 0x48) + 0xF8, live[i].hit, r->hit.flags)) return false;
    if (c) {
      if (live[i].bullet) MAIN_FN(bullet_action_t, 0x386BA70)(live[i].bullet);
      uintptr_t cached = c + 0x168;
      if (!bind_ref(bind, cached + 0x20, live[i].cached_hook, r->cached_hook.flags) ||
          !bind_ref(bind, cached + 0x38, live[i].cached_attachment, r->cached_attachment.flags)) return false;
      stage("place hook actor", r->key, r->index);
      uintptr_t phys = ptr(ptr(hook, 0x270), 0x50);
      if (!mapped(phys, 0x40, false) || !z64hd_game->actor_force_set_pos ||
          !MAIN_FN(move_actor_t, z64hd_game->actor_force_set_pos)(phys, r->pos, r->rot, true)) return false;
      for (unsigned j = 0; j < 6; j++)
        state_copy((uint8_t *)r->states[j].data, ptr(c, 0x38 + j * 8), j, true);
      memcpy(restored_cached_bone[i], r->cached_bone, sizeof(r->cached_bone));
      *(uintptr_t *)(cached + 0x50) = (uintptr_t)restored_cached_bone[i];
      memcpy((void *)(cached + 0x10), r->cached_record + 0x10, 4);
      memcpy((void *)(cached + 0x58), r->cached_record + 0x58, 0xA0);
      memcpy((void *)(c + 0x100), r->component_vectors, 24);
      memcpy((void *)(c + 0x12C), r->component_vectors + 24, 24);
      memcpy((void *)(c + 0x264), r->component_motion, 64);
      memcpy((void *)(c + 0x20), r->component_flags, sizeof(r->component_flags));
      memcpy((void *)(c + 0x260), r->component_tail, sizeof(r->component_tail));
      *(uintptr_t *)(c + 0x30) = ptr(c, 0x38 + r->current_state * 8);
      if (live[i].query) {
        uintptr_t q = live[i].query;
        memcpy((void *)(q + 0x4C), r->query_origin, 12);
        memcpy((void *)(q + 0x58), r->query_direction, 12);
        /* Same empty result values as native 2F9F0E8..2F9F108.
         * +98 count, +A0 allocation, +E0 query object remain live. */
        memset((void *)(q + 0xA8), 0, 0x32);
        *(uint32_t *)(q + 0xD0) = UINT32_MAX;
        *(uint16_t *)(q + 0x94) = 0;
        log_printf("hs memfile: restored idle empty HitCheck for %08x/%u", r->key, r->index);
      }
    }
    memcpy(restored_bone[i], r->bone, sizeof(r->bone));
    *(uintptr_t *)(rec + 0x50) = (uintptr_t)restored_bone[i];
    memcpy((void *)(rec + 0x10), r->record + 0x10, 4);
    memcpy((void *)(rec + 0x58), r->record + 0x58, 0xA0);
    memcpy((void *)(live[i].b + 0x24), r->bucket, sizeof(r->bucket));
    if (live[i].bullet) {
      stage("restore native Bullet motion and registration", r->key, r->index);
      if (!restore_bullet(live[i].bullet, live[i].body, r)) return false;
      log_printf("hs memfile: restored native Bullet for %08x/%u enabled %u suppressed %u",
                 r->key, r->index, r->bullet_enabled, r->body_suppressed);
    }
    hsstore_snapshot_restore(r->key, r->tracked_storage);
    log_printf("hs memfile: restored %08x/%u state %u, target %u (experimental)",
               r->key, r->index, r->current_state, r->hit.kind);
  }
  hstrace_take("memfile-restored");
  hstrace_after_restore();
  return true;
}

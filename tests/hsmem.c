/* Real snapshot/restore code with simulated actor slots and native bind/move calls.
 * This verifies relocation and writes, not the game's hookshot behavior. */
#include <assert.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include "z64hd.h"
static bool fake_bind(uintptr_t h, uintptr_t actor, uint32_t flags);
static bool fake_move(uintptr_t physics, const float *pos, const float *rot, bool now);
static void fake_enable(uintptr_t p), fake_disable(uintptr_t p);
static void fake_position(uintptr_t p, const float *v), fake_rotation(uintptr_t p, const float *v);
static void fake_velocity(uintptr_t p, const float *v), fake_angular(uintptr_t p, const float *v);
static void fake_suppress(uintptr_t p, bool value);
static uintptr_t function_at(uint32_t off)
{
  if (off == 0x1234) return (uintptr_t)fake_move;
  if (off == 0x386BA20) return (uintptr_t)fake_enable;
  if (off == 0x386BA70) return (uintptr_t)fake_disable;
  if (off == 0x386BB80) return (uintptr_t)fake_position;
  if (off == 0x386BC60) return (uintptr_t)fake_rotation;
  if (off == 0x386BBC0) return (uintptr_t)fake_velocity;
  if (off == 0x386BCD0) return (uintptr_t)fake_angular;
  if (off == 0x1A9C00) return (uintptr_t)fake_suppress;
  assert(off == 0x2ACC80 || off == 0x2BC440);
  return (uintptr_t)fake_bind;
}
#undef MAIN_FN
#define MAIN_FN(type, off) ((type)function_at(off))
#include "../src/ootgz/hsmem.c"
#include "../src/ootgz/hstrace.c"

static struct z64hd_build game = { .version = "1.0.0", .actor_force_set_pos = 0x1234 };
const struct z64hd_build *z64hd_game = &game;
uintptr_t z64hd_main = 0x100000000ull;
static struct { uintptr_t base; size_t size; unsigned perm; } regions[128];
static unsigned region_count;
static bool tracked[2];
static int binds, moves;
static unsigned fail_bind;
static _Alignas(8) uint8_t actors[4][0x400], slots[4][0x60], tables[3][0x480];
static _Alignas(8) uint8_t manager[0x138], buckets[2][0x38], records[2][0xF8];
static _Alignas(8) uint8_t comps[2][0x738], states[2][6][0x110], physics[2][0x40], pre[0x90];
static _Alignas(8) uint8_t hc_table[0x30], hc_rows[16], hc_object[0xE8];
static _Alignas(8) uint8_t roots[2][0x198], btables[2][0x18], brows[2][0x18];
static _Alignas(8) uint8_t bullets[2][0x138], bodies[2][0x178], contacts[2][0xA8];
static unsigned bullet_enables, bullet_disables;
static unsigned hitcheck_lines;
static const char *names[4] = { "Link", "Shootable_Hook", "Shootable_Hook", "Obj_HookshotTarget" };
static void reg(void *p, size_t n, unsigned perm)
{ regions[region_count++] = (typeof(regions[0])){ (uintptr_t)p, n, perm }; }
bool sys_mapped(uintptr_t p, size_t n, uint32_t perm)
{
  for (unsigned i = 0; i < region_count; i++)
    if (p >= regions[i].base && n <= regions[i].size && p - regions[i].base <= regions[i].size - n &&
        (regions[i].perm & perm) == perm) return true;
  return false;
}
uintptr_t sys_ptr(uintptr_t p) { uintptr_t v = 0; if (sys_mapped(p, 8, 1)) memcpy(&v, (void *)p, 8); return v; }
bool sys_read32(uintptr_t p, uint32_t *out)
{ if (!sys_mapped(p, 4, 1)) return false; memcpy(out, (void *)p, 4); return true; }
void log_printf(const char *fmt, ...) {
  if (!strcmp(fmt, "hstrace: %s %lx +%03x %s")) {
    va_list ap; va_start(ap, fmt); const char *tag = va_arg(ap, const char *);
    if (!strcmp(tag, "hitcheck")) hitcheck_lines++;
    va_end(ap);
  }
}
uintptr_t link_actor(void) { return (uintptr_t)actors[0]; }
bool hsstore_snapshot_tracked(uint32_t key) { return tracked[key == keys[1]]; }
void hsstore_snapshot_restore(uint32_t key, bool value) { tracked[key == keys[1]] = value; }
int actors_named(const char *name, uintptr_t *out, int max)
{
  int n = 0;
  for (unsigned i = 0; i < 4 && n < max; i++)
    if (!strcmp(name, names[i])) out[n++] = (uintptr_t)actors[i];
  return n;
}
static void q(void *p, unsigned off, uintptr_t value) { memcpy((uint8_t *)p + off, &value, 8); }
static void w(void *p, unsigned off, uint32_t value) { memcpy((uint8_t *)p + off, &value, 4); }
static void fake_enable(uintptr_t p) { bullet_enables++; w((void *)p, 0x48, 1); q((void *)p,0x120,0x5555); }
static void fake_disable(uintptr_t p) {
  bullet_disables++;
  if (word(p,0x48)&1) w((void *)ptr(p,0xF0),8,0);
  w((void *)p,0x48,0); q((void *)p,0x120,0);
}
static void fake_vector(uintptr_t p, const float *v, unsigned off, unsigned n) {
  memcpy((void *)(p+off),v,n); memcpy((void *)(p+off+0x48),v,n);
}
static void fake_position(uintptr_t p, const float *v) { fake_vector(p,v,0x4C,12); }
static void fake_rotation(uintptr_t p, const float *v) { fake_vector(p,v,0x58,36); }
static void fake_velocity(uintptr_t p, const float *v) { fake_vector(p,v,0x7C,12); }
static void fake_angular(uintptr_t p, const float *v) { fake_vector(p,v,0x88,12); }
static void fake_suppress(uintptr_t p, bool value) {
  uintptr_t flags=ptr(p,0x70); q((void *)p,0x70,(flags&~(1u<<11))|((uintptr_t)value<<11));
}
static bool fake_bind(uintptr_t h, uintptr_t a, uint32_t flags)
{
  binds++;
  if (fail_bind && (unsigned)binds == fail_bind) return false;
  q((void *)h, 8, a ? ptr(a, 0x1B0) : 0);
  w((void *)h, 0x10, a ? word(a, 0x18) : UINT32_MAX);
  *(uint16_t *)(h + 0x16) = (uint16_t)flags;
  return a != 0; /* native empty-target binding clears the link but returns false */
}
static bool fake_move(uintptr_t p, const float *pos, const float *rot, bool now)
{
  moves++;
  for (unsigned i = 0; i < 2; i++) if (p == (uintptr_t)physics[i]) {
    memcpy(actors[i+1] + 0x31C, pos, 12); memcpy(actors[i+1] + 0x328, rot, 36); return true;
  }
  return false;
}
static void setup(void)
{
  region_count = binds = moves = fail_bind = 0;
  memset(actors, 0, sizeof(actors)); memset(tables, 0, sizeof(tables));
  memset(records, 0, sizeof(records)); memset(comps, 0, sizeof(comps)); memset(states, 0, sizeof(states));
  memset(roots,0,sizeof(roots)); memset(bullets,0,sizeof(bullets)); memset(bodies,0,sizeof(bodies));
  memset(contacts,0,sizeof(contacts)); bullet_enables=bullet_disables=0;
  reg(actors, sizeof(actors), 3); reg(slots, sizeof(slots), 3); reg(tables, sizeof(tables), 3);
  reg(manager, sizeof(manager), 3); reg(buckets, sizeof(buckets), 3); reg(records, sizeof(records), 3);
  reg(comps, sizeof(comps), 3); reg(states, sizeof(states), 3); reg(physics, sizeof(physics), 3); reg(pre, sizeof(pre), 3);
  reg(roots,sizeof(roots),3); reg(btables,sizeof(btables),3); reg(brows,sizeof(brows),3);
  reg(bullets,sizeof(bullets),3); reg(bodies,sizeof(bodies),3); reg(contacts,sizeof(contacts),3);
  static const char bone[] = "Root";
  reg((void *)bone, sizeof(bone), 1);
  for (unsigned i = 0; i < 4; i++) {
    reg((void *)names[i], strlen(names[i]) + 1, 1);
    q(actors[i], 0x20, (uintptr_t)names[i]); w(actors[i], 0x18, 100 + i); w(actors[i], 0x2C, 6);
    q(actors[i], 0x1B0, (uintptr_t)slots[i]); q(slots[i], 0x40, (uintptr_t)actors[i]); w(slots[i], 0x48, 100+i);
    if (i < 3) q(actors[i], 0x270, (uintptr_t)tables[i]);
  }
  q(actors[3], 0x3D8, (uintptr_t)pre); q(pre, 0x88, 0x123456789ull);
  q(tables[0], 0x3D8, (uintptr_t)manager); q(manager, 0x20, (uintptr_t)buckets); w(manager, 0x2C, 2);
  for (unsigned i = 0; i < 2; i++) {
    w(buckets[i], 0, keys[i]); w(buckets[i], 8, 1); q(buckets[i], 0x10, (uintptr_t)records[i]);
    q(records[i], 0x50, (uintptr_t)bone); fake_bind((uintptr_t)records[i]+0x20, (uintptr_t)actors[i+1], 0);
    fake_bind((uintptr_t)records[i]+0x38, i ? 0 : (uintptr_t)actors[3], 0);
    records[i][0xDE] = 0; records[i][0xDF] = 2; records[i][0xE0] = i;
    records[i][0xD9] = 0x28; w(records[i], 0xAC, 0x41200000); tracked[i] = !i;
    q(tables[i+1], 0x3D0, (uintptr_t)comps[i]); q(tables[i+1], 0x50, (uintptr_t)physics[i]);
    q(physics[i],0x20,(uintptr_t)roots[i]); q(roots[i],0xE0,(uintptr_t)btables[i]);
    q(roots[i],0x190,(uintptr_t)bodies[i]); w(btables[i],8,1); q(btables[i],0x10,(uintptr_t)brows[i]);
    q(brows[i],0,(uintptr_t)bullets[i]); w(brows[i],8,0x59F6B911);
    q(bullets[i],0,z64hd_main+0x4BD2270); q(bullets[i],0xF0,(uintptr_t)contacts[i]);
    w(bullets[i],0xF8,2); w(bullets[i],0x48,!i); q(bodies[i],0,z64hd_main+0x4BB1230);
    w(bullets[i],0x4C,0x42322BDA); w(bullets[i],0x94,0x42322BDA);
    q(bodies[i],0x70,i ? 0 : 1u<<11);
    q(comps[i], 0, z64hd_main + 0x2000); q(comps[i], 0x18, (uintptr_t)actors[i+1]); w(comps[i], 0xD8, 7);
    q(comps[i], 0x168+0x50, (uintptr_t)bone);
    fake_bind((uintptr_t)comps[i]+0x168+0x20, (uintptr_t)actors[i+1], 0);
    fake_bind((uintptr_t)comps[i]+0x168+0x38, i ? 0 : (uintptr_t)actors[3], 0);
    comps[i][0x168+0xDE] = 0; comps[i][0x168+0xDF] = 2; comps[i][0x168+0xE0] = i;
    w(comps[i], 0x168+0xAC, 0x41200000);
    w(comps[i], 0x100, 0x7FC00000); w(comps[i], 0x10C, 0x7FC00000);
    w(comps[i], 0x12C, 0x7FC00000); w(comps[i], 0x138, 0x7FC00000);
    w(comps[i], 0x264, 0); w(comps[i], 0x29C, 0);
    w(comps[i], 0x24, 2); q(comps[i], 0x30, (uintptr_t)states[i][2]); comps[i][0x20] = 1;
    for (unsigned j = 0; j < 6; j++) {
      q(comps[i], 0x38 + j*8, (uintptr_t)states[i][j]);
      q(states[i][j], 0, z64hd_main + 0x3000 + j*0x200);
      q(states[i][j], 0x18, (uintptr_t)actors[i+1]); q(states[i][j], 0x48, (uintptr_t)comps[i]);
      states[i][j][0x54] = (uint8_t)(40+j);
    }
    fake_bind((uintptr_t)states[i][2]+0xF8, i ? 0 : (uintptr_t)actors[3], 0);
  }
  reg(hc_table, sizeof(hc_table), 1); reg(hc_rows, sizeof(hc_rows), 1);
  reg(hc_object, sizeof(hc_object), 1);
  q(tables[1], 0x338, (uintptr_t)hc_table);
  q(hc_table, 0x20, (uintptr_t)hc_rows); w(hc_table, 0x2C, 1);
  w(hc_rows, 0, 0x72CE0D7B); q(hc_rows, 8, (uintptr_t)hc_object);
  memset(hc_object, 0xA5, sizeof(hc_object));
  binds = moves = 0;
}
int main(void)
{
  _Static_assert(sizeof(hsmem_record_t) == 3000, "HSHT v4 disk record");
  _Static_assert(sizeof(hsmem_snapshot_t) == 24008, "HSHT v4 disk snapshot");
  /* Trace the fixture, including a detached named hook, without changing game bytes. */
  setup();
  unsigned char before[sizeof(actors)+sizeof(comps)+sizeof(states)+sizeof(records)+sizeof(hc_object)];
  size_t off = 0;
#define KEEP(a) do { memcpy(before+off, a, sizeof(a)); off += sizeof(a); } while (0)
  KEEP(actors); KEEP(comps); KEEP(states); KEEP(records); KEEP(hc_object);
#undef KEEP
  hstrace_take("shot-start"); hstrace_after_restore();
  for (int i=0; i<33; i++) hstrace_frame();
  assert(hitcheck_lines == 8 * 7); /* initial, 3 shot follows, 3 restore follows */
  off = 0;
#define CHECK(a) do { assert(!memcmp(before+off, a, sizeof(a))); off += sizeof(a); } while (0)
  CHECK(actors); CHECK(comps); CHECK(states); CHECK(records); CHECK(hc_object);
#undef CHECK
  puts("PASS: diagnostic capture/follow-up leaves simulated game memory unchanged");
  hsmem_snapshot_t saved;
  setup(); assert(hsmem_capture(&saved)); assert(saved.count == 2 && saved.records[0].hit.kind == 3);
  assert(saved.records[0].bullet_enabled && saved.records[0].body_suppressed);
  fake_disable((uintptr_t)bullets[0]);
  w(bullets[0],0x4C,0x4225A14D); w(bullets[0],0x7C,0x40F476B5);
  q(bodies[0],0x70,0); q(bullets[0],0x130,0xABCDEF); /* live reference survives */
  /* Change generation, move the scene target, consume storage and overwrite all six state bodies. */
  w(actors[3], 0x18, 999); w(slots[3], 0x48, 999);
  fake_bind((uintptr_t)states[0][2]+0xF8, 0, 0); fake_bind((uintptr_t)records[0]+0x38, 0, 0);
  records[0][0xE0] = 1; records[0][0xDF] = 4; tracked[0] = false;
  comps[0][0x168+0xDE] = 3; w(comps[0], 0x168+0xAC, 0x41F00000);
  w(comps[0], 0x100, 0x42200000); w(comps[0], 0x264, 0x27F); w(comps[0], 0x29C, 2);
  w(states[0][2], 0x24, 1); w(states[0][2], 0x2C, 0x3F800000); w(states[0][2], 0x38, 7);
  fake_bind((uintptr_t)comps[0]+0x168+0x38, 0, 0);
  for (unsigned j = 0; j < 6; j++) states[0][j][0x54] = 0;
  assert(hsmem_restore(&saved, false));
  assert(!records[0][0xE0] && records[0][0xDF] == 2 && tracked[0]);
  assert(word((uintptr_t)states[0][2], 0x108) == 999); /* rebuilt identity, not captured 103 */
  assert(linked_actor((uintptr_t)states[0][2]+0xF8) == (uintptr_t)actors[3]);
  for (unsigned j = 0; j < 6; j++) assert(states[0][j][0x54] == 40+j);
  assert(word((uintptr_t)records[1], 0xE0) == 1 && !tracked[1]);
  assert(moves == 2);
  assert(word((uintptr_t)bullets[0],0x48)==1 && ptr((uintptr_t)bullets[0],0x120)==0x5555);
  assert(!memcmp(bullets[0]+0x4C,saved.records[0].bullet_motion,144));
  assert(suppressed((uintptr_t)bodies[0]));
  assert(ptr((uintptr_t)bullets[0],0x130)==0xABCDEF);
  assert(!word((uintptr_t)contacts[0],8)); /* no invented/restored contact pointer */
  assert(!word((uintptr_t)bullets[1],0x48));
  puts("PASS: consumed controller motion restored and registered via native APIs; live pointers preserved; contacts not fabricated");
  assert(!comps[0][0x168+0xDE] && word((uintptr_t)comps[0], 0x168+0xAC) == 0x41200000);
  assert(word((uintptr_t)comps[0], 0x100) == 0x7FC00000 && !word((uintptr_t)comps[0], 0x264));
  assert(!word((uintptr_t)comps[0], 0x29C));
  assert(!word((uintptr_t)states[0][2], 0x24) && !word((uintptr_t)states[0][2], 0x2C) && !word((uintptr_t)states[0][2], 0x38));
  assert(linked_actor((uintptr_t)comps[0]+0x168+0x38) == (uintptr_t)actors[3]);
  puts("PASS: consumed-shot regression restores cached record, scalar header and component vectors/motion");
  puts("PASS: both weapons, all six state bodies, request state, tracker and fresh target generation");

  setup(); assert(hsmem_capture(&saved));
  w(actors[3], 0x2C, 7); binds = moves = 0;
  assert(!hsmem_restore(&saved, true)); assert(!binds && !moves);
  w(actors[3], 0x2C, 6); q(states[1][3], 0, z64hd_main + 0x9999);
  assert(!hsmem_restore(&saved, true)); assert(!binds && !moves);
  puts("PASS: missing target and mismatched class fail before writes");

  setup(); q(actors[3], 0x3D8, 0); assert(hsmem_capture(&saved));
  assert(saved.records[0].hit.kind == 4);
  assert(!hsmem_restore(&saved, false)); /* disk imports cannot trust session IDs */
  assert(hsmem_restore(&saved, true));
  w(slots[3], 0x48, 999); assert(!hsmem_capture(&saved)); assert(saved.count == 0);
  puts("PASS: session-only actor IDs restricted to RAM; stale handles rejected on capture");

  setup(); assert(hsmem_capture(&saved));
  saved.count = HSMEM_RECORDS+1; assert(!hsmem_valid(&saved));
  saved.count = 2; saved.records[0].bone[0] = 1; memset(saved.records[0].bone, 1, 64);
  assert(!hsmem_valid(&saved));
  setup(); assert(hsmem_capture(&saved));
  saved.records[1].key = saved.records[0].key; assert(!hsmem_valid(&saved));
  puts("PASS: invalid sizes, unterminated strings and duplicate records rejected");
  setup(); assert(hsmem_capture(&saved));
  w(bullets[0],0xF8,3); binds=moves=0;
  assert(!hsmem_restore(&saved,true)); assert(!binds&&!moves);
  w(bullets[0],0xF8,2); w(bullets[0],0x48,9);
  assert(!hsmem_restore(&saved,true)); assert(!binds&&!moves);
  assert(!hsmem_capture(&saved)); /* don't advertise an unsupported stored state */
  setup(); assert(hsmem_capture(&saved)); saved.records[0].bullet_motion[0]=__builtin_nanf("");
  assert(!hsmem_valid(&saved));
  puts("PASS: unsupported controller mode/flags and nonfinite payload rejected before restoration");
  setup();
  for (unsigned i=0; i<region_count; i++)
    if (regions[i].base == (uintptr_t)hc_object) regions[i].perm = 3;
  memset(hc_object, 0, sizeof(hc_object));
  q(hc_object, 0, z64hd_main + 0x4B06970); w(hc_object, 0xD0, UINT32_MAX);
  w(hc_object, 0x4C, 0x42323D8C); w(hc_object, 0x60, 0x3F800000);
  q(hc_object, 0xA0, 0x123456789ull); /* live allocation must remain untouched */
  assert(hsmem_capture(&saved)); assert(saved.records[0].empty_query_vtable == 0x4B06970);
  uint8_t header[0x4C]; memcpy(header, hc_object, sizeof(header));
  hc_object[0x94] = 4; w(hc_object, 0xD0, 639); w(hc_object, 0xA8, 0x42321034);
  w(hc_object, 0x4C, 0x4232763C); w(hc_object, 0x60, 0xB6480000);
  assert(hsmem_restore(&saved, true));
  assert(query_is_empty((uintptr_t)hc_object));
  assert(word((uintptr_t)hc_object, 0x4C) == 0x42323D8C);
  assert(word((uintptr_t)hc_object, 0x60) == 0x3F800000);
  assert(ptr((uintptr_t)hc_object, 0xA0) == 0x123456789ull);
  assert(!memcmp(header, hc_object, sizeof(header)));
  q(hc_object, 0, z64hd_main + 0x9999); binds = moves = 0;
  assert(!hsmem_restore(&saved, true)); assert(!binds && !moves);
  puts("PASS: empty query pose/status restoration clears consumed result without copying pointers or body IDs");
  puts("PASS: missing/mismatched query class refuses restoration before writes");
  setup();
  static _Alignas(8) uint8_t cset[0xA8], entries[2][0x40], pair[0x70];
  reg(cset,sizeof(cset),1); reg(entries,sizeof(entries),1); reg(pair,sizeof(pair),1);
  q(entries[0],0,(uintptr_t)pair); q(entries[0],0x10,(uintptr_t)pair);
  w(cset,0xA0,1); w(cset,8,2); q(cset,0x28,(uintptr_t)entries);
  trace_contact_records=0; contact_set((uintptr_t)cset); assert(trace_contact_records==2);
  w(cset,0xA0,2); w(cset,0xC,2); q(cset,0x38,(uintptr_t)entries);
  trace_contact_records=0; contact_set((uintptr_t)cset); assert(trace_contact_records==2);
  cset[0xA4]=1; w(cset,0x74,0x20); q(cset,0x68,(uintptr_t)entries[0]+0x20);
  q(entries[1],0,(uintptr_t)pair);
  q(entries[0],0x28,(uintptr_t)entries[1]+0x20);
  q(entries[1],0x28,(uintptr_t)cset+0x60);
  uint8_t original[sizeof(cset)+sizeof(entries)+sizeof(pair)];
  memcpy(original,cset,sizeof(cset)); memcpy(original+sizeof(cset),entries,sizeof(entries));
  memcpy(original+sizeof(cset)+sizeof(entries),pair,sizeof(pair));
  trace_contact_records=0; contact_set((uintptr_t)cset); assert(trace_contact_records==2);
  assert(!memcmp(original,cset,sizeof(cset)));
  assert(!memcmp(original+sizeof(cset),entries,sizeof(entries)));
  assert(!memcmp(original+sizeof(cset)+sizeof(entries),pair,sizeof(pair)));
  q(entries[1],0x28,(uintptr_t)entries[0]+0x20);
  trace_contact_records=0; contact_set((uintptr_t)cset); assert(trace_contact_records==2);
  cset[0xA4]=0; w(cset,0xC,257);
  trace_contact_records=0; contact_set((uintptr_t)cset); assert(trace_contact_records==0);
  puts("PASS: both contact arrays, intrusive contact list, corrupt cycle/count guards; no fixture writes");


  return 0;
}

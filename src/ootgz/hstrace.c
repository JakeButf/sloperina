#include "hstrace.h"
#include "enemyhp.h"
#include "link.h"
#include "sys.h"
#include "z64hd.h"

/* Diagnostic bytes are only logged, never fed to restore. Include hooks not
 * linked to the current Link's manager: a file switch may replace that manager.
 * 0x738 includes the type-7 contact coordinates at main+2E569B4..2E569BC.
 * A mapping check is a read guard, not proof of an allocation's exact extent. */
static bool trace_same(const char *a, const char *b)
{ while (*a && *a == *b) { a++; b++; } return *a == *b; }
static unsigned snapshots, follow_frame;
static bool follow;
static unsigned shot_follow, shot_traces;
static bool shot_pending;
static uintptr_t read_ptr(uintptr_t p, unsigned off)
{ return p && sys_mapped(p + off, 8, SYS_PERM_R) ? sys_ptr(p + off) : 0; }
static void bytes(const char *tag, uintptr_t p, unsigned begin, unsigned end)
{
  if (!p || end < begin || !sys_mapped(p + begin, end - begin, SYS_PERM_R)) {
    log_printf("hstrace: %s %lx unreadable +%x..%x", tag, (unsigned long)p, begin, end);
    return;
  }
  const char digits[] = "0123456789abcdef";
  for (unsigned at = begin; at < end; at += 32) {
    char hex[65]; unsigned n = end - at < 32 ? end - at : 32;
    for (unsigned j = 0; j < n; j++) {
      unsigned b = *(const volatile unsigned char *)(p + at + j);
      hex[2*j] = digits[b >> 4]; hex[2*j+1] = digits[b & 15];
    }
    hex[2*n] = 0;
    log_printf("hstrace: %s %lx +%03x %s", tag, (unsigned long)p, at, hex);
  }
}
/* main+CFBAD0 resolves this 16-byte hash table; main+2FEE6B0
 * consumes HitCheck (hash 72CE0D7B) flags +94 and result +A8..D7.
 * Read only. Keep container/owner pointers live and never copy these bytes back.
 */
static void hitcheck(uintptr_t actor, const char *tag)
{
  uintptr_t table = read_ptr(read_ptr(actor, 0x270), 0x338);
  uintptr_t rows = read_ptr(table, 0x20);
  uint32_t count = 0;
  if (!table || !sys_read32(table + 0x2C, &count) || count > 256 || !rows ||
      !sys_mapped(rows, count * 16u, SYS_PERM_R)) return;
  for (unsigned i = 0; i < count; i++) {
    uint32_t key = 0;
    if (sys_read32(rows + i*16, &key) && key == 0x72CE0D7Bu) {
      uintptr_t q = read_ptr(rows + i*16, 8);
      /* +E0 is the optional contact filter consumed by 2F9F160. */
      bytes(tag, q, 0, 0xE8);
      uintptr_t filter = read_ptr(q, 0xE0);
      if (filter) {
        bytes("hitcheck-contact-filter", filter, 0, 0x28);
        bytes("hitcheck-filter-vtable", read_ptr(filter, 0), 0, 0x38);
        bytes("hitcheck-filter-include", read_ptr(filter, 0x18), 0, 8);
        bytes("hitcheck-filter-exclude", read_ptr(filter, 0x20), 0, 8);
      }
    }
  }
}
/* Native HitCheck collector 2F9F160 chooses the named Bullet controller (+F0)
 * or falls back to the physical body's +158 contact set. 6CE310 handles
 * array mode1 (+8/+28), array mode2 (+C/+38) and intrusive mode2 (+60/+74).
 * Dump entries without classifying them as hits or restoring any pointers. */
static unsigned trace_contact_records;
static void contact_entry(uintptr_t entry)
{
  if (trace_contact_records >= 24) { log_printf("hstrace: contact record budget reached"); return; }
  trace_contact_records++;
  bytes("contact-entry", entry, 0, 0x10);
  uintptr_t pair = read_ptr(entry, 0);
  bytes("contact-pair", pair, 0, 0x70);
  /* Pair +60/+68 are body references (D32CF0). Body +160 is the ID
   * consumed by 2F9F07C; preserve it in diagnostics, never in restore. */
  for (unsigned off = 0x60; off <= 0x68; off += 8) {
    if (off == 0x60) {
      uint32_t flags = 0;
      if (!pair || !sys_read32(pair + 0x5C, &flags) || (flags & 0x800)) continue;
    }
    uintptr_t body = read_ptr(pair, off);
    bytes("contact-peer-body", body, 0, 0x178);
  }
}
static void contact_set(uintptr_t set)
{
  uint32_t mode = 0, count = 0;
  if (!set || !sys_read32(set + 0xA0, &mode)) return;
  bytes("physics-contact-set", set, 0, 0xA5);
  if (mode == 1 || (mode == 2 && sys_mapped(set + 0xA4, 1, SYS_PERM_R) &&
      *(const uint8_t *)(set + 0xA4) != 1)) {
    unsigned count_off = mode == 1 ? 8 : 0xC, data_off = mode == 1 ? 0x28 : 0x38;
    if (!sys_read32(set + count_off, &count) || count > 256) {
      log_printf("hstrace: invalid contact count"); return;
    }
    uintptr_t data = read_ptr(set, data_off);
    if (count && (!data || !sys_mapped(data, count*16u, SYS_PERM_R))) return;
    for (unsigned i=0; i<count && i<16 && trace_contact_records<24; i++) contact_entry(data+i*16u);
    if (count > 16) log_printf("hstrace: contact array truncated at 16 of %u", count);
  } else if (mode == 2) {
    uint32_t displacement = 0;
    if (!sys_read32(set + 0x74, &displacement) || displacement > 0x400) return;
    uintptr_t head = set + 0x60, node = read_ptr(set, 0x68), seen[16];
    unsigned n = 0;
    while (node && node != head && n < 16 && trace_contact_records < 24) {
      bool repeated = false;
      for (unsigned j=0;j<n;j++) if (seen[j]==node) repeated=true;
      if (repeated || node < displacement) { log_printf("hstrace: invalid contact list cycle"); return; }
      seen[n++] = node;
      contact_entry(node-displacement);
      node = read_ptr(node, 8);
    }
    if (node != head) log_printf("hstrace: contact linked list truncated/unreadable");
  }
}
static void named_collision_bodies(uintptr_t physics)
{
  uintptr_t table = read_ptr(physics, 0xE0), rows = read_ptr(table, 0x10);
  uint32_t count = 0;
  if (!table || !sys_read32(table + 8, &count) || count > 64 || !rows ||
      !sys_mapped(rows, count*0x18u, SYS_PERM_R)) return;
  bytes("collision-body-table", table, 0, 0x18);
  for (unsigned i=0;i<count && i<16;i++) {
    uintptr_t row = rows+i*0x18u, body = read_ptr(row,0);
    bytes("named-collision-body-row", row, 0, 0x18);
    /* Bullet +48 flags, +4C..DB current/previous motion, +F0 contacts,
     * +108..127 manager node and +130 external contact collection (386CED0).
     * These are diagnostics only; list links must never be copied back. */
    bytes("named-collision-body", body, 0, 0x138);
    contact_set(read_ptr(body,0xF0));
  }
  if (count>16) log_printf("hstrace: named collision bodies truncated at 16 of %u",count);
}

static void collision_trace(uintptr_t actor)
{
  hitcheck(actor, "hitcheck");
  uintptr_t components = read_ptr(actor, 0x270);
  /* These are distinct structures consumed by flight update: main+2FECCDC,
   * main+2FEEF9C. Log only established headers, not arbitrary heap extents. */
  uintptr_t physics = read_ptr(read_ptr(components, 0x50), 0x20);
  uintptr_t body = read_ptr(physics, 0x190);
  bytes("hook-physics-body", body, 0, 0x224);
  /* Native body setter 1A9C00 and consumer 1D7900 distinguish pending
   * filter requests (+60) from applied flags (+70). */
  bytes("hook-body-pending", read_ptr(body, 0x60), 0, 0x108);
  bytes("hook-body-filter", read_ptr(body, 0x150), 0, 0x40);
  /* HitCheck chooses the named controller, so keep only the fallback header.
   * Avoid repeatedly dumping its duplicate external contact records. */
  bytes("physics-contact-set", read_ptr(body, 0x158), 0, 0xA5);
  named_collision_bodies(physics);
  uintptr_t contacts = read_ptr(read_ptr(components, 0x3B8), 0x70);
  bytes("hook-contact-list", contacts, 0, 0x1C);
}

static void hook(uintptr_t actor)
{
  uintptr_t c = read_ptr(read_ptr(actor, 0x270), 0x3D0);
  uint32_t type = 0;
  if (!c || !sys_read32(c + 0xD8, &type) || type != 7 || read_ptr(c, 0x18) != actor) {
    log_printf("hstrace: hook %lx component unavailable", (unsigned long)actor);
    return;
  }
  bytes("hook-identity", actor, 0x18, 0x30);
  bytes("hook-transform", actor, 0x31C, 0x34C);
  bytes("component", c, 0, 0x738);
  collision_trace(actor);
  static const unsigned sizes[6] = { 0x68, 0x58, 0x110, 0x78, 0x90, 0x68 };
  for (unsigned i = 0; i < 6; i++) {
    char tag[16]; snprintf(tag, sizeof(tag), "state-%u", i);
    bytes(tag, read_ptr(c, 0x38 + 8*i), 0, sizes[i]);
  }
}
void hstrace_take(const char *reason)
{
  /* A bounded diagnostic session; restart the game to start another. */
  if (snapshots >= 48) return;
  if (trace_same(reason, "shot-start") && shot_traces < 3) {
    shot_traces++; shot_follow = 0; shot_pending = true;
  }
  unsigned serial = ++snapshots;
  trace_contact_records = 0;
  uintptr_t link = link_actor();
  log_printf("hstrace: BEGIN %u %s link %lx main %lx", serial, reason,
             (unsigned long)link, (unsigned long)z64hd_main);
  hitcheck(link, "link-hitcheck");
  uintptr_t a = read_ptr(read_ptr(link, 0x270), 0x3D8);
  bytes("manager", a, 0, 0x138);
  uint32_t n = 0;
  uintptr_t b = read_ptr(a, 0x20);
  if (a && sys_read32(a + 0x2C, &n) && n <= 64 && b && sys_mapped(b, n*0x38u, SYS_PERM_R)) {
    for (unsigned i = 0; i < n; i++) {
      uintptr_t row = b + i*0x38u; uint32_t key = 0, count = 0;
      if (!sys_read32(row, &key) || (key != 0x9472DF51u && key != 0xAD28A0F2u)) continue;
      bytes("bucket", row, 0, 0x38);
      if (sys_read32(row + 8, &count) && count <= 8)
        bytes("records", read_ptr(row, 0x10), 0, count*0xF8u);
    }
  }
  uintptr_t actors[8]; int count = actors_named("Shootable_Hook", actors, 8);
  log_printf("hstrace: named hooks %d (limit 8; includes detached hooks)", count);
  for (int i = 0; i < count && i < 8; i++) hook(actors[i]);
  log_printf("hstrace: END %u", serial);
}
void hstrace_after_restore(void) { follow = true; follow_frame = 0; }
void hstrace_frame(void)
{
  if (shot_pending) {
    shot_follow++;
    if (shot_follow == 1 || shot_follow == 2 || shot_follow == 4) {
      char reason[32]; snprintf(reason, sizeof(reason), "shot-follow-%u", shot_follow);
      hstrace_take(reason);
    }
    if (shot_follow >= 4) shot_pending = false;
  }
  if (!follow) return;
  follow_frame++;
  if (follow_frame == 1 || follow_frame == 8 || follow_frame == 32) {
    char reason[32]; snprintf(reason, sizeof(reason), "restore-follow-%u", follow_frame);
    hstrace_take(reason);
  }
  if (follow_frame >= 32) follow = false;
}

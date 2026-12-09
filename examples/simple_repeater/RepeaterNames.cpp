// RepeaterNames.cpp -- see RepeaterNames.h.

#include "RepeaterNames.h"
#include <string.h>

RepeaterNames::RepeaterNames() { clear(); }

void RepeaterNames::clear() {
  memset(slots, 0, sizeof(slots));
  memset(last_seen, 0, sizeof(last_seen));
  memset(used, 0, sizeof(used));
  save_flag.reset();
}

void RepeaterNames::shorten(const char* in, char* out) {
  size_t n = 0;
  for (const char* p = in; *p && n < RNAMES_NAME_MAX; p++) {
    unsigned char c = (unsigned char)*p;
    if (c < 0x20 || c > 0x7e) continue;          // drop emoji and control bytes
    if (c == ',' || c == '>') c = ' ';           // our list/path separators
    if (c == ' ' && (n == 0 || out[n - 1] == ' ')) continue;   // trim, squeeze
    out[n++] = (char)c;
  }
  while (n && out[n - 1] == ' ') n--;
  out[n] = 0;
}

void RepeaterNames::learn(const uint8_t* pub_key, const char* name) {
  if (pub_key == NULL || name == NULL) return;
  char shortname[RNAMES_NAME_MAX + 1];
  shorten(name, shortname);
  if (shortname[0] == 0) return;
  const uint32_t now = millis();

  int slot = -1;
  for (int i = 0; i < RNAMES_SLOTS; i++) {
    if (used[i] && memcmp(slots[i].key, pub_key, 3) == 0) { slot = i; break; }
  }
  if (slot >= 0) {
    last_seen[slot] = now;
    if (strcmp(slots[slot].name, shortname) != 0) {
      memset(slots[slot].name, 0, sizeof(slots[slot].name));
      strcpy(slots[slot].name, shortname);
      save_flag.markDirty();
    }
    return;
  }
  for (int i = 0; i < RNAMES_SLOTS; i++) {        // free slot, else least recently heard
    if (!used[i]) { slot = i; break; }
    if (slot < 0 || (uint32_t)(now - last_seen[i]) > (uint32_t)(now - last_seen[slot])) slot = i;
  }
  memset(&slots[slot], 0, sizeof(slots[slot]));
  memcpy(slots[slot].key, pub_key, 3);
  strcpy(slots[slot].name, shortname);
  used[slot] = true;
  last_seen[slot] = now;
  save_flag.markDirty();
}

const char* RepeaterNames::lookup(const uint8_t* hop, uint8_t len) const {
  if (hop == NULL || len == 0 || len > 3) return NULL;
  const char* found = NULL;
  for (int i = 0; i < RNAMES_SLOTS; i++) {
    if (!used[i] || memcmp(slots[i].key, hop, len) != 0) continue;
    if (found && strcmp(found, slots[i].name) != 0) return NULL;   // ambiguous prefix
    found = slots[i].name;
  }
  return found;
}

int RepeaterNames::count() const {
  int n = 0;
  for (int i = 0; i < RNAMES_SLOTS; i++) if (used[i]) n++;
  return n;
}

// ---------------------------------------------------------------- persistence
// File: magic(4) version(1) count(1) entries(count*16) crc16(2).

static bool namesWrite(File& f, void* ctx) {
  const RepeaterNames& rn = *(const RepeaterNames*)ctx;
  static uint8_t all[6 + RNAMES_SLOTS * sizeof(RepeaterNameEntry)];   // static: keep it off the stack
  memcpy(all, RNAMES_MAGIC, 4);
  all[4] = RNAMES_VERSION;
  size_t n = 6;
  uint8_t count = 0;
  for (int i = 0; i < RNAMES_SLOTS; i++) {
    if (!rn.isUsed(i)) continue;
    memcpy(all + n, &rn.entries()[i], sizeof(RepeaterNameEntry));
    n += sizeof(RepeaterNameEntry);
    count++;
  }
  all[5] = count;
  uint16_t crc = crc16_ccitt(all, n);
  return f.write(all, n) == n && f.write((const uint8_t*)&crc, 2) == 2;
}

// Reads and checks a whole file. On success fills `out` (may be NULL) and
// returns the entry count, else -1.
static int namesRead(File& f, RepeaterNameEntry* out) {
  static uint8_t all[6 + RNAMES_SLOTS * sizeof(RepeaterNameEntry) + 2 + 1];   // off the stack
  size_t n = 0;
  while (n < sizeof(all)) {
    int got = f.read(all + n, sizeof(all) - n);
    if (got <= 0) break;
    n += (size_t)got;
  }
  if (n < 8 || memcmp(all, RNAMES_MAGIC, 4) != 0 || all[4] != RNAMES_VERSION) return -1;
  int count = all[5];
  if (count > RNAMES_SLOTS) return -1;
  size_t payload = 6 + (size_t)count * sizeof(RepeaterNameEntry);
  if (n != payload + 2) return -1;
  uint16_t crc;
  memcpy(&crc, all + payload, 2);
  if (crc != crc16_ccitt(all, payload)) return -1;
  for (int i = 0; i < count; i++) {
    const RepeaterNameEntry* e = (const RepeaterNameEntry*)(all + 6 + i * sizeof(RepeaterNameEntry));
    if (memchr(e->name, 0, sizeof(e->name)) == NULL || e->name[0] == 0) return -1;
    if (out) memcpy(&out[i], e, sizeof(*e));
  }
  return count;
}

static bool namesValidate(File& f, void* ctx) {
  (void)ctx;
  return namesRead(f, NULL) >= 0;
}

void RepeaterNames::save(FILESYSTEM* fs) {
  if (saveStaged(fs, RNAMES_FILE, namesWrite, this, namesValidate, NULL, namesValidate, NULL)) {
    save_flag.clear();
  } else {
    save_flag.retryLater();
  }
}

void RepeaterNames::load(FILESYSTEM* fs) {
  clear();
  char path[64];
  PersistLoadSource src = chooseConfigToLoad(fs, RNAMES_FILE, namesValidate, NULL, path, sizeof(path));
  if (src == PERSIST_LOAD_NONE) return;
  File file = fsOpenRead(fs, path);
  if (!file) return;
  int count = namesRead(file, slots);
  file.close();
  if (count < 0) { clear(); return; }
  for (int i = 0; i < count; i++) used[i] = true;   // last_seen 0: oldest first to go
  if (src == PERSIST_LOAD_RECOVERED) save_flag.markDirty();
}

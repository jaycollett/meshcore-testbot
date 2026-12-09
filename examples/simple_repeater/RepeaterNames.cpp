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

void RepeaterNames::learn(const uint8_t* pub_key, const char* name, int32_t lat, int32_t lon) {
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
    // an advert without a location does not erase one we already know
    // ...and a GPS repeater's jitter (under about 100 m) is not worth a flash write
    const int32_t dlat = lat - slots[slot].lat, dlon = lon - slots[slot].lon;
    const bool moved = dlat > 1000 || dlat < -1000 || dlon > 1000 || dlon < -1000;
    if ((lat || lon) && moved) {
      slots[slot].lat = lat;
      slots[slot].lon = lon;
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
  slots[slot].lat = lat;
  slots[slot].lon = lon;
  used[slot] = true;
  last_seen[slot] = now;
  save_flag.markDirty();
}

int RepeaterNames::find(const uint8_t* hop, uint8_t len) const {
  if (hop == NULL || len == 0 || len > 3) return -1;
  int found = -1;
  for (int i = 0; i < RNAMES_SLOTS; i++) {
    if (!used[i] || memcmp(slots[i].key, hop, len) != 0) continue;
    if (found >= 0) return -1;   // two known repeaters share this prefix
    found = i;
  }
  return found;
}

const char* RepeaterNames::lookup(const uint8_t* hop, uint8_t len) const {
  int i = find(hop, len);
  return i < 0 ? NULL : slots[i].name;
}

bool RepeaterNames::location(const uint8_t* hop, uint8_t len, int32_t* lat, int32_t* lon) const {
  int i = find(hop, len);
  if (i < 0 || (slots[i].lat == 0 && slots[i].lon == 0)) return false;
  *lat = slots[i].lat;
  *lon = slots[i].lon;
  return true;
}

int RepeaterNames::count() const {
  int n = 0;
  for (int i = 0; i < RNAMES_SLOTS; i++) if (used[i]) n++;
  return n;
}

// ---------------------------------------------------------------- persistence
// File: magic(4) version(1) count(1) entries(count*24) crc16(2).
// Version 1 files (16-byte entries: key and name, no location) still load.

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
  if (n < 8 || memcmp(all, RNAMES_MAGIC, 4) != 0 || (all[4] != RNAMES_VERSION && all[4] != 1)) return -1;
  const size_t esize = all[4] == 1 ? 16 : sizeof(RepeaterNameEntry);
  int count = all[5];
  if (count > RNAMES_SLOTS) return -1;
  size_t payload = 6 + (size_t)count * esize;
  if (n != payload + 2) return -1;
  uint16_t crc;
  memcpy(&crc, all + payload, 2);
  if (crc != crc16_ccitt(all, payload)) return -1;
  for (int i = 0; i < count; i++) {
    RepeaterNameEntry e;
    memset(&e, 0, sizeof(e));
    memcpy(&e, all + 6 + i * esize, esize);
    if (memchr(e.name, 0, sizeof(e.name)) == NULL || e.name[0] == 0) return -1;
    if (out) out[i] = e;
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

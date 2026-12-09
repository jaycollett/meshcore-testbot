// RepeaterNames.h -- remembers repeater names from their adverts so the test
// bot can say "Ridge Top" instead of "5438". Keyed by the first 3 bytes of the
// public key, which is what path hashes are (1, 2 or 3 bytes of it).

#ifndef _REPEATER_NAMES_H
#define _REPEATER_NAMES_H

#include <Arduino.h>
#include <helpers/IdentityStore.h>   // FILESYSTEM typedef
#include "PersistUtil.h"

#define RNAMES_FILE        "/bot_names"
#define RNAMES_MAGIC       "BOTN"
#define RNAMES_VERSION     2   // v2 adds the location
#define RNAMES_SLOTS       64
#define RNAMES_NAME_MAX    12    // shortened display name, NUL not included

struct RepeaterNameEntry {
  uint8_t key[3];
  char    name[RNAMES_NAME_MAX + 1];
  int32_t lat, lon;                  // micro-degrees; 0,0 = not known
};                                   // 24 B
static_assert(sizeof(RepeaterNameEntry) == 24, "name entry is 24 bytes");

class RepeaterNames {
  RepeaterNameEntry slots[RNAMES_SLOTS];
  uint32_t last_seen[RNAMES_SLOTS];  // millis, RAM only (eviction order)
  bool used[RNAMES_SLOTS];
  LazySave save_flag;

public:
  RepeaterNames();
  void clear();

  // A signature-verified repeater advert. Only a new key or a changed name
  // dirties the file; a refresh just bumps the eviction clock.
  void learn(const uint8_t* pub_key, const char* name, int32_t lat = 0, int32_t lon = 0);

  // Location of a path hop, when known and the prefix is unambiguous.
  bool location(const uint8_t* hop, uint8_t len, int32_t* lat, int32_t* lon) const;

  // Name for a path hop (1..3 bytes of the key). NULL when unknown or when
  // more than one remembered repeater shares that prefix.
  const char* lookup(const uint8_t* hop, uint8_t len) const;

  int count() const;
  int find(const uint8_t* hop, uint8_t len) const;   // slot, or -1 if unknown/ambiguous

  void load(FILESYSTEM* fs);
  void save(FILESYSTEM* fs);
  void loop(FILESYSTEM* fs) { if (save_flag.due()) save(fs); }

  // Shorten a display name: printable ASCII only, trimmed, at most
  // RNAMES_NAME_MAX chars, no characters that would confuse a path line.
  static void shorten(const char* in, char* out);

  const RepeaterNameEntry* entries() const { return slots; }
  bool isUsed(int i) const { return used[i]; }
};

#endif // _REPEATER_NAMES_H

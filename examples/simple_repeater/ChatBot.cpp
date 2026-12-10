// ChatBot.cpp — see ChatBot.h for the wiring contract and BOT.md for behaviour.

#include "ChatBot.h"
#include "CliUtil.h"
#include "KeyedChannel.h"
#include <ctype.h>
#include <helpers/TxtDataHelpers.h>   // TXT_TYPE_PLAIN

enum BotReply { BOT_NONE, BOT_PING, BOT_HELP, BOT_PATH };

// ---------------------------------------------------------------- state

ChatBot::ChatBot() : ctx(NULL), send(NULL), jitter(NULL) {
  resetToDefaults();
}

void ChatBot::resetToDefaults() {
  enabled = false;
  memset(name, 0, sizeof(name));   // the whole array is written to /bot_cfg
  memset(psk, 0, sizeof(psk));
  psk_len = 0;
  chan_hash = 0;
  last_reply_ms = 0;
  has_replied = false;
  opts = BOT_DEFAULT_OPTS;
  opts2 = 0;
  memset(sender_locs, 0, sizeof(sender_locs));
  self_lat = self_lon = 0;
  memset(test_log, 0, sizeof(test_log));
  pending_copies = 0;
  budget = BOT_DEFAULT_BUDGET;
  max_hops = 0;
  budget_credit_ms = BOT_BUDGET_WINDOW_MS;   // a full bucket at boot
  budget_seen_ms = 0;
  capped = too_far = 0;
  answered_boot = answered_total = saved_total = 0;
  stats_saved_ms = 0;
  screen_wake = false;
  cooldown_s = BOT_DEFAULT_COOLDOWN_S;
  memset(trigger, 0, sizeof(trigger));
  memset(chan_name, 0, sizeof(chan_name));
  memset(&pending, 0, sizeof(pending));
  memset(recent, 0, sizeof(recent));
  yielded = 0;
  cooled = 0;
  memset(heard, 0, sizeof(heard));
  heard_next = 0;
  // ctx/send/jitter are wiring, not config state: a load() must not clear them
  save_flag.reset();
}

void ChatBot::begin(FILESYSTEM* fs, void* ctx, SendFn send, JitterFn jitter) {
  // wiring is injected first: load() may decide the config needs a repair save
  this->ctx = ctx;
  this->send = send;
  this->jitter = jitter;
  load(fs);
  names.load(fs);
  loadStats(fs);
}

void ChatBot::onRepeaterAdvert(const uint8_t* pub_key, const char* name, int32_t lat, int32_t lon) {
  if (!enabled) return;   // an idle bot writes nothing to flash
  const bool geo = !(opts2 & BOT_OPT2_DIST_OFF);
  if (!(opts & BOT_OPT_NAMES) && !geo) return;
  if (!geo) lat = lon = 0;
  names.learn(pub_key, name, lat, lon);
}

void ChatBot::loop(FILESYSTEM* fs) {
  tick();
  if (save_flag.due()) save(fs);
  names.loop(fs);
  if (answered_total != saved_total && (uint32_t)(millis() - stats_saved_ms) >= BOT_STATS_SAVE_MS) {
    saveStats(fs);
  }
}

void ChatBot::cancelPending() {
  pending.active = false;
}

void ChatBot::onRawRx(const mesh::Packet* pkt) {
  if (!enabled || psk_len == 0 || !(opts & BOT_OPT_HEARD)) return;
  if (pkt->getPayloadType() != PAYLOAD_TYPE_GRP_TXT || pkt->payload_len < 1) return;
  if (pkt->payload[0] != chan_hash) return;
  Heard& h = heard[heard_next];
  heard_next = (uint8_t)((heard_next + 1) % BOT_HEARD_RING);
  pkt->calculatePacketHash(h.hash);
  uint8_t size = pkt->getPathHashSize();
  uint8_t bytes = pkt->getPathByteLen();
  if (size > sizeof(h.hop)) size = sizeof(h.hop);
  if (bytes == 0 || bytes > MAX_PATH_SIZE || bytes < size) {
    h.hop_len = 0;
  } else {
    memcpy(h.hop, &pkt->path[bytes - size], size);
    h.hop_len = size;
  }
  h.snr_q = pkt->_snr;
  h.used = true;
}

static void fmtSnr(char* out, size_t sz, int q) {
  const char* sign = q < 0 ? "-" : "";
  unsigned a = (unsigned)(q < 0 ? -q : q);
  unsigned whole = a / 4, frac = (a % 4) * 25;
  if (frac == 0) snprintf(out, sz, "%s%u", sign, whole);
  else if (frac % 10 == 0) snprintf(out, sz, "%s%u.%u", sign, whole, frac / 10);
  else snprintf(out, sz, "%s%u.%02u", sign, whole, frac);
}

uint32_t ChatBot::tsHint() const {
  if (pending.req_ts == 0) return 0;
  return pending.req_ts + (uint32_t)(millis() - pending.rx_ms) / 1000u;
}

bool ChatBot::sendText(uint32_t delay_ms, const char* text, size_t len) {
  uint8_t hs = pending.hash_size >= 1 && pending.hash_size <= 3 ? pending.hash_size : 1;
  return send(ctx, psk, chan_hash, pending.profile, delay_ms, text, len, tsHint(), hs);
}

// FNV-1a over a display name (sender labels and advert names).
static uint32_t nameHash(const char* s) {
  uint32_t h = 2166136261u;
  for (; *s; s++) { h ^= (uint8_t)*s; h *= 16777619u; }
  return h;
}

void ChatBot::onLocatedAdvert(const char* name, int32_t lat, int32_t lon) {
  if (!enabled || name == NULL || name[0] == 0 || (lat == 0 && lon == 0)) return;
  if (opts2 & BOT_OPT2_DIST_OFF) return;
  const uint32_t h = nameHash(name), now = millis();
  SenderLoc* slot = NULL;
  for (SenderLoc& x : sender_locs) {
    if (x.used && x.name_hash == h) { slot = &x; break; }
  }
  if (!slot) {
    for (SenderLoc& x : sender_locs) {
      if (!x.used) { slot = &x; break; }
      if (!slot || (uint32_t)(now - x.ms) > (uint32_t)(now - slot->ms)) slot = &x;
    }
  }
  slot->used = true;
  slot->name_hash = h;
  slot->lat = lat;
  slot->lon = lon;
  slot->ms = now;
}

int ChatBot::collectRoute(RoutePoint pts[MAX_PATH_SIZE + 2], bool* complete) const {
  int n = 0;
  bool all = true;
  if (pending.sender_loc) { pts[n].idx = 0; pts[n].lat = pending.sender_lat; pts[n].lon = pending.sender_lon; n++; }
  else all = false;
  uint8_t hop = 0;
  if (pending.hash_size) {
    for (uint8_t i = 0; i + pending.hash_size <= pending.path_bytes; i += pending.hash_size) {
      hop++;
      int32_t lat, lon;
      if (names.location(&pending.path[i], pending.hash_size, &lat, &lon)) {
        pts[n].idx = hop; pts[n].lat = lat; pts[n].lon = lon; n++;
      } else {
        all = false;
      }
    }
  }
  if (self_lat || self_lon) { pts[n].idx = (uint8_t)(hop + 1); pts[n].lat = self_lat; pts[n].lon = self_lon; n++; }
  else all = false;
  *complete = all;
  return n;
}

void ChatBot::formatDistance(char* out, size_t cap) const {
  out[0] = 0;
  if (opts2 & BOT_OPT2_DIST_OFF) return;
  RoutePoint pts[MAX_PATH_SIZE + 2];
  bool complete;
  int n = collectRoute(pts, &complete);
  if (n < 2) return;
  double metres = 0;
  for (int i = 1; i < n; i++) metres += geoDistanceM(pts[i - 1].lat, pts[i - 1].lon, pts[i].lat, pts[i].lon);
  char num[16];
  geoFormatDistance(num, sizeof(num), metres, (opts2 & BOT_OPT2_KM) != 0);
  // With a point missing (usually the sender), the known stretch is the least
  // the path can be, never an estimate of the whole: say "at least".
  snprintf(out, cap, "%s%s", num, complete ? "" : "+");
}

// ---------------------------------------------------------------- display

void ChatBot::noteAnswered() {
  answered_boot++;
  answered_total++;
  for (int i = BOT_LOG_SIZE - 1; i > 0; i--) test_log[i] = test_log[i - 1];
  LoggedTest& r = test_log[0];
  memset(&r, 0, sizeof(r));
  snprintf(r.sender, sizeof(r.sender), "%s", pending.sender);
  r.hash_size = pending.hash_size;
  r.hops = pending.hash_size ? pending.path_bytes / pending.hash_size : 0;
  r.path_bytes = pending.path_bytes > BOT_LOG_PATH_BYTES ? BOT_LOG_PATH_BYTES : pending.path_bytes;
  memcpy(r.path, pending.path, r.path_bytes);
  r.copies = pending_copies;
  r.snr_q = pending.snr_q;
  r.ms = millis();
  r.used = true;
}

static void fmtAge(char* out, size_t cap, uint32_t now, uint32_t then) {
  uint32_t mins = (int32_t)(now - then) < 0 ? 0 : (uint32_t)(now - then) / 60000u;
  if (mins < 60) snprintf(out, cap, "%lum", (unsigned long)mins);
  else if (mins < 60 * 48) snprintf(out, cap, "%luh", (unsigned long)(mins / 60));
  else snprintf(out, cap, "%lud", (unsigned long)(mins / 1440));
}

int ChatBot::screenLines(char lines[][24], int max, int page) const {
  if (!enabled || psk_len == 0 || max < 1 || (opts2 & BOT_OPT2_SCREEN_OFF)) return 0;
  int n = 0;
  const uint32_t now = millis();
  char age[8];
  if ((page & 1) && test_log[0].used) {
    // the last test: who, then one hop per line (what the channel reply said)
    const LoggedTest& r = test_log[0];
    fmtAge(age, sizeof(age), now, r.ms);
    snprintf(lines[n++], 24, "%.8s %uh %d %s", r.sender, (unsigned)r.hops, r.snr_q / 4, age);
    if (r.hops == 0 && n < max) snprintf(lines[n++], 24, "direct");
    const uint8_t stored = r.hash_size ? r.path_bytes / r.hash_size : 0;
    for (uint8_t h = 0; h < stored && n < max; h++) {
      if (n == max - 1 && h + 1 < r.hops) {      // last line, more hops than fit
        snprintf(lines[n++], 24, "+%u more hops", (unsigned)(r.hops - h));
        break;
      }
      char label[RNAMES_NAME_MAX + 8];
      hopLabel(&r.path[h * r.hash_size], r.hash_size, label, sizeof(label));
      snprintf(lines[n++], 24, "%u %s", (unsigned)(h + 1), label);
    }
    return n;
  }
  snprintf(lines[n++], 24, "Tests: %lu (%lu all)", (unsigned long)answered_boot, (unsigned long)answered_total);
  for (int i = 0; i < BOT_RECENT_TESTS && n < max; i++) {
    const LoggedTest& r = test_log[i];
    if (!r.used) break;
    fmtAge(age, sizeof(age), now, r.ms);
    // whole dB is enough on a small screen
    snprintf(lines[n++], 24, "%.8s %uh %d %s", r.sender, (unsigned)r.hops, r.snr_q / 4, age);
  }
  if (n == 1 && n < max) snprintf(lines[n++], 24, "Waiting for a test");
  return n;
}

// "1 Alice 2h 6.5 3m; 2 Bob 0h -2 1h; ... (+12 more)" -- newest first, as many
// as fit one CLI reply.
void ChatBot::formatLog(char* out, size_t cap) const {
  CliBuf buf(out, cap);
  const uint32_t now = millis();
  int total = 0;
  for (const LoggedTest& r : test_log) if (r.used) total++;
  if (total == 0) { buf.addStr("bot log: no tests answered since boot"); return; }
  buf.addStr("bot log:");
  int shown = 0;
  for (int i = 0; i < total; i++) {
    const LoggedTest& r = test_log[i];
    char snr[12], age[8], item[48];
    fmtSnr(snr, sizeof(snr), r.snr_q);
    fmtAge(age, sizeof(age), now, r.ms);
    snprintf(item, sizeof(item), "%s %d %s %uh %s %s", i ? ";" : "", i + 1, r.sender, (unsigned)r.hops, snr, age);
    if (strlen(out) + strlen(item) + 14 > cap) break;   // keep room for "; (+NN more)"
    buf.addStr(item);
    shown++;
  }
  if (shown < total) buf.add("; (+%d more)", total - shown);
}

// "3: Alice, 12m ago, 2 hops, snr 6.5, heard 2x, path Downtown > 5438"
bool ChatBot::formatLogEntry(int n, char* out, size_t cap) const {
  if (n < 1 || n > BOT_LOG_SIZE || !test_log[n - 1].used) return false;
  const LoggedTest& r = test_log[n - 1];
  char snr[12], age[8];
  fmtSnr(snr, sizeof(snr), r.snr_q);
  fmtAge(age, sizeof(age), millis(), r.ms);
  CliBuf buf(out, cap);
  buf.add("%d: %s, %s ago, ", n, r.sender, age);
  if (r.hops == 0) buf.addStr("direct");
  else buf.add("%u hop%s", (unsigned)r.hops, r.hops == 1 ? "" : "s");
  buf.add(", snr %s", snr);
  if (r.copies >= 2) buf.add(", heard %ux", (unsigned)r.copies);
  if (r.hops) {
    buf.addStr(", path");
    const uint8_t stored = r.hash_size ? r.path_bytes / r.hash_size : 0;
    for (uint8_t h = 0; h < stored; h++) {
      char label[RNAMES_NAME_MAX + 8];
      hopLabel(&r.path[h * r.hash_size], r.hash_size, label, sizeof(label));
      buf.add("%s %s", h ? " >" : "", label);
    }
    if (stored < r.hops) buf.addStr(" > ...");
  }
  return true;
}

// ---------------------------------------------------------------- airtime budget

void ChatBot::budgetRefill(uint32_t now) {
  uint32_t gained = (uint32_t)(now - budget_seen_ms);
  budget_seen_ms = now;
  if (gained >= BOT_BUDGET_WINDOW_MS || budget_credit_ms + gained >= BOT_BUDGET_WINDOW_MS) {
    budget_credit_ms = BOT_BUDGET_WINDOW_MS;
  } else {
    budget_credit_ms += gained;
  }
}

void ChatBot::setBudget(uint8_t n) {
  if (n > BOT_BUDGET_MAX) n = BOT_BUDGET_MAX;
  if (n == budget) return;
  budget = n;
  budget_credit_ms = BOT_BUDGET_WINDOW_MS;
  budget_seen_ms = millis();
  save_flag.markDirty();
}

void ChatBot::setMaxHops(uint8_t n) {
  if (n > BOT_MAXHOPS_MAX) n = BOT_MAXHOPS_MAX;
  if (n == max_hops) return;
  max_hops = n;
  save_flag.markDirty();
}

struct BotStatsRecord { char magic[4]; uint32_t total; };

static bool statsWrite(File& f, void* ctx) {
  BotStatsRecord rec;
  memcpy(rec.magic, "BOTS", 4);
  rec.total = *(const uint32_t*)ctx;
  uint16_t crc = crc16_ccitt((const uint8_t*)&rec, sizeof(rec));
  return f.write((const uint8_t*)&rec, sizeof(rec)) == sizeof(rec)
      && f.write((const uint8_t*)&crc, sizeof(crc)) == sizeof(crc);
}

static bool statsRead(File& f, uint32_t* total) {
  uint8_t raw[sizeof(BotStatsRecord) + 3];
  size_t n = 0;
  while (n < sizeof(raw)) {
    int got = f.read(raw + n, sizeof(raw) - n);
    if (got <= 0) break;
    n += (size_t)got;
  }
  if (n != sizeof(BotStatsRecord) + 2 || memcmp(raw, "BOTS", 4) != 0) return false;
  uint16_t crc;
  memcpy(&crc, raw + sizeof(BotStatsRecord), 2);
  if (crc != crc16_ccitt(raw, sizeof(BotStatsRecord))) return false;
  if (total) memcpy(total, raw + 4, 4);
  return true;
}

static bool statsValidate(File& f, void* ctx) { (void)ctx; return statsRead(f, NULL); }

void ChatBot::saveStats(FILESYSTEM* fs) {
  stats_saved_ms = millis();   // success or not: never retry at loop speed
  uint32_t total = answered_total;
  if (saveStaged(fs, BOT_STATS_FILE, statsWrite, &total, statsValidate, NULL, statsValidate, NULL)) {
    saved_total = total;
  }
}

void ChatBot::loadStats(FILESYSTEM* fs) {
  char path[64];
  if (chooseConfigToLoad(fs, BOT_STATS_FILE, statsValidate, NULL, path, sizeof(path)) == PERSIST_LOAD_NONE) return;
  File file = fsOpenRead(fs, path);
  if (!file) return;
  uint32_t total = 0;
  if (statsRead(file, &total)) { answered_total = saved_total = total; }
  file.close();
}

int ChatBot::collectHeard(HeardEntry list[BOT_HEARD_RING], int* n_out) const {
  int n = 0, copies = 0;
  if (opts & BOT_OPT_HEARD) {
    for (const Heard& h : heard) {
      if (!h.used || memcmp(h.hash, pending.pkt_hash, MAX_HASH_SIZE) != 0) continue;
      copies++;
      int j = 0;
      for (; j < n; j++) {
        if (list[j].hop_len == h.hop_len && memcmp(list[j].hop, h.hop, h.hop_len) == 0) break;
      }
      if (j == n) { memcpy(list[n].hop, h.hop, 3); list[n].hop_len = h.hop_len; list[n].snr_q = h.snr_q; n++; }
      else if (h.snr_q > list[j].snr_q) list[j].snr_q = h.snr_q;
    }
    for (int a = 1; a < n; a++) {               // insertion sort, strongest first
      HeardEntry e = list[a]; int b = a - 1;
      while (b >= 0 && list[b].snr_q < e.snr_q) { list[b + 1] = list[b]; b--; }
      list[b + 1] = e;
    }
  }
  *n_out = n;
  return copies;
}

// "\nheard 3x: 5438 6.5, A8B4 -2, direct 9" -- one entry per distinct last
// hop (best SNR kept), strongest first. Nothing when only one copy arrived:
// the first line already says everything.
void ChatBot::appendHeard(char* out, size_t out_sz) const {
  HeardEntry list[BOT_HEARD_RING];
  int n = 0;
  int copies = collectHeard(list, &n);
  if (copies < 2) return;
  size_t len = strlen(out);
  CliBuf buf(out + len, out_sz - len);
  buf.add("\nheard %dx:", copies);
  for (int i = 0; i < n && i < BOT_HEARD_MAX_LIST; i++) {
    char hop[RNAMES_NAME_MAX + 8];
    hopLabel(list[i].hop, list[i].hop_len, hop, sizeof(hop));
    char snr[12];
    fmtSnr(snr, sizeof(snr), list[i].snr_q);
    buf.add("%s %s %s", i ? "," : "", hop, snr);
  }
  if (n > BOT_HEARD_MAX_LIST) buf.addStr(", ...");
}

// Append one line if it fits whole; otherwise mark the cut once with "...".
// The first line follows the "<name>: " prefix directly (ends in a space).
static bool addLine(char* out, size_t out_sz, const char* line, bool* cut) {
  if (*cut) return false;
  size_t len = strlen(out);
  const bool sep = len && out[len - 1] != ' ';
  size_t add = strlen(line) + (sep ? 1 : 0);
  if (len + add + 1 <= out_sz) {
    if (sep) out[len++] = '\n';
    strcpy(out + len, line);
    return true;
  }
  *cut = true;
  if (len + 4 + 1 <= out_sz) strcpy(out + len, "\n...");
  return false;
}

// Split layout:
//   1) "TestBot: @[Alice] | 3 hops | snr 6.5 | heard 2x"
//   2) "1A2B: Downtown\n5438: Ridge Top\n9999\nheard: Ridge Top 6.5, A8B4 -2"
// The second message is sent only when it has something to say.
void ChatBot::sendSplit() {
  HeardEntry list[BOT_HEARD_RING];
  int n = 0;
  const int copies = collectHeard(list, &n);
  pending_copies = (uint8_t)(copies > 255 ? 255 : copies);
  const uint8_t hops = pending.hash_size ? pending.path_bytes / pending.hash_size : 0;

  char first[BOT_TEXT_MAX + 1];
  CliBuf buf(first, sizeof(first));
  buf.addStr(pending.head);
  if (pending.kind == BOT_PATH) {
    if (hops == 0) buf.addStr(" | direct");
    else buf.add(" | %u hop%s", (unsigned)hops, hops == 1 ? "" : "s");
  }
  if (opts & BOT_OPT_SNR) {
    char snr[12];
    fmtSnr(snr, sizeof(snr), pending.snr_q);
    buf.add(" | snr %s", snr);
  }
  char dist[20];
  formatDistance(dist, sizeof(dist));
  if (dist[0]) buf.add(" | %s", dist);
  if (copies >= 2) buf.add(" | heard %dx", copies);
  if (!sendText(0, first, strlen(first))) {
    last_reply_ms = pending.prev_reply_ms;    // a failed send leaves no rate state behind
    has_replied = pending.prev_has_replied;
    budget_credit_ms += budgetCost();
    return;
  }
  noteAnswered();
  if (pending.brief) return;   // "test": the summary is the whole answer

  // Apps read a channel text as "<sender>: <text>", so the hop list carries
  // the bot's name too; otherwise "1A2B: Downtown" would show as from "1A2B".
  // It also mentions the requester again, so both messages notify them and
  // stay tied together when several people test at once.
  char second[BOT_TEXT_MAX + 1];
  snprintf(second, sizeof(second), "%s", pending.head);   // "<name>: @[<sender>]", then the lines
  const size_t prefix_len = strlen(second);
  bool cut = false;
  static const char hex[] = "0123456789ABCDEF";
  if (pending.kind == BOT_PATH) {
    for (uint8_t i = 0; i + pending.hash_size <= pending.path_bytes && pending.hash_size; i += pending.hash_size) {
      char line[RNAMES_NAME_MAX + 12];
      size_t k = 0;
      for (uint8_t b = 0; b < pending.hash_size && b < 3; b++) {
        line[k++] = hex[pending.path[i + b] >> 4];
        line[k++] = hex[pending.path[i + b] & 0x0F];
      }
      line[k] = 0;
      const char* nm = (opts & BOT_OPT_NAMES) ? names.lookup(&pending.path[i], pending.hash_size) : NULL;
      if (nm) snprintf(line + k, sizeof(line) - k, ": %s", nm);
      if (!addLine(second, sizeof(second), line, &cut)) break;
    }
  }
  if (copies >= 2 && !cut) {
    char line[BOT_TEXT_MAX + 1];
    CliBuf hb(line, sizeof(line));
    hb.addStr("heard:");
    for (int i = 0; i < n && i < BOT_HEARD_MAX_LIST; i++) {
      char hop[RNAMES_NAME_MAX + 8];
      hopLabel(list[i].hop, list[i].hop_len, hop, sizeof(hop));
      char snr[12];
      fmtSnr(snr, sizeof(snr), list[i].snr_q);
      hb.add("%s %s %s", i ? "," : "", hop, snr);
    }
    if (n > BOT_HEARD_MAX_LIST) hb.addStr(", ...");
    addLine(second, sizeof(second), line, &cut);
  }
  if (strlen(second) > prefix_len) sendText(BOT_SECOND_MSG_DELAY_MS, second, strlen(second));
}

void ChatBot::tick() {
  if (!pending.active) return;
  if ((int32_t)(millis() - pending.due_ms) < 0) return;
  pending.active = false;
  if (!enabled || psk_len == 0 || send == NULL) return;
  if ((opts & BOT_OPT_SPLIT) && pending.kind != BOT_HELP) { sendSplit(); return; }
  if ((opts & BOT_OPT_HEARD) && !pending.brief) appendHeard(pending.text, sizeof(pending.text));
  {
    HeardEntry list[BOT_HEARD_RING];
    int n = 0;
    const int copies = collectHeard(list, &n);
    pending_copies = (uint8_t)(copies > 255 ? 255 : copies);
  }
  if (pending.kind != BOT_HELP) {
    // compact layout: the distance as an extra line, when it fits
    char extra[20];
    bool cut = false;
    formatDistance(extra, sizeof(extra));
    if (extra[0]) addLine(pending.text, sizeof(pending.text), extra, &cut);
  }
  pending.len = (uint16_t)strlen(pending.text);
  if (!sendText(0, pending.text, pending.len)) {
    // a failed send leaves no rate state behind
    last_reply_ms = pending.prev_reply_ms;
    has_replied = pending.prev_has_replied;
    budget_credit_ms += budgetCost();
  } else if (pending.kind != BOT_HELP) {
    noteAnswered();
  }
}

void ChatBot::setEnabled(bool on) {
  if (enabled == on) return;
  enabled = on;
  if (!on) cancelPending();
  save_flag.markDirty();
}

void ChatBot::setOption(uint8_t bit, bool on) {
  uint8_t next = on ? (uint8_t)(opts | bit) : (uint8_t)(opts & ~bit);
  if (next == opts) return;
  opts = next;
  save_flag.markDirty();
}

void ChatBot::setOption2(uint8_t bit, bool on) {
  uint8_t next = on ? (uint8_t)(opts2 | bit) : (uint8_t)(opts2 & ~bit);
  if (next == opts2) return;
  opts2 = next;
  save_flag.markDirty();
}

void ChatBot::setCooldown(uint16_t seconds) {
  if (seconds > BOT_COOLDOWN_MAX_S) seconds = BOT_COOLDOWN_MAX_S;
  if (seconds == cooldown_s) return;
  cooldown_s = seconds;
  save_flag.markDirty();
}

// A trigger is one printable word: letters, digits and a few marks, no
// spaces, stored lowercase because matching is case-insensitive.
static bool validTrigger(const char* w) {
  size_t n = strlen(w);
  if (n < 1 || n > BOT_TRIGGER_MAX) return false;
  for (const char* c = w; *c; c++) {
    unsigned char ch = (unsigned char)*c;
    if (!(isalnum(ch) || ch == '!' || ch == '?' || ch == '-' || ch == '_' || ch == '.' ||
          ch == '#' || ch == '/')) return false;
  }
  return true;
}

bool ChatBot::setTrigger(const char* word) {
  char next[BOT_TRIGGER_MAX + 1];
  memset(next, 0, sizeof(next));
  if (word != NULL && word[0] != 0) {
    if (!validTrigger(word)) return false;
    for (size_t i = 0; word[i]; i++) next[i] = (char)tolower((unsigned char)word[i]);
  }
  if (memcmp(next, trigger, sizeof(trigger)) == 0) return true;
  memcpy(trigger, next, sizeof(trigger));
  save_flag.markDirty();
  return true;
}

// FNV-1a over the raw sender label. Collisions only cost a missed reply.
static uint32_t senderHash(const char* s) {
  uint32_t h = 2166136261u;
  for (; *s; s++) { h ^= (uint8_t)*s; h *= 16777619u; }
  return h;
}

bool ChatBot::senderCooling(uint32_t hash, uint32_t now) const {
  if (cooldown_s == 0) return false;
  const uint32_t window = (uint32_t)cooldown_s * 1000u;
  for (const RecentSender& r : recent) {
    if (r.used && r.hash == hash && (uint32_t)(now - r.ms) < window) return true;
  }
  return false;
}

void ChatBot::noteSender(uint32_t hash, uint32_t now) {
  RecentSender* slot = NULL;
  for (RecentSender& r : recent) {            // same sender: refresh in place
    if (r.used && r.hash == hash) { slot = &r; break; }
  }
  if (!slot) {
    for (RecentSender& r : recent) {          // else a free slot, else the oldest
      if (!r.used) { slot = &r; break; }
      if (!slot || (uint32_t)(now - r.ms) > (uint32_t)(now - slot->ms)) slot = &r;
    }
  }
  slot->used = true;
  slot->hash = hash;
  slot->ms = now;
}

void ChatBot::setName(const char* n) {
  if (n == NULL) n = "";
  if (strcmp(name, n) == 0) return;
  StrHelper::strzcpy(name, n, sizeof(name));
  save_flag.markDirty();
}

bool ChatBot::setChannel(const char* value) {
  if (value == NULL || value[0] == 0) return false;
  uint8_t key[PUB_KEY_SIZE];
  uint8_t len, hash;
  if (!parseChannelSpec(value, key, &len, &hash)) return false;
  char nm[sizeof(chan_name)];
  memset(nm, 0, sizeof(nm));
  if (value[0] == '#' && strlen(value) <= BOT_CHAN_NAME_MAX) strcpy(nm, value);
  const bool same_name = memcmp(nm, chan_name, sizeof(nm)) == 0;
  if (len == psk_len && hash == chan_hash && memcmp(psk, key, sizeof(psk)) == 0) {
    // same key: still remember the name (a record from older firmware has none)
    if (!same_name) { memcpy(chan_name, nm, sizeof(nm)); save_flag.markDirty(); }
    return true;
  }
  memcpy(chan_name, nm, sizeof(nm));
  cancelPending();
  memcpy(psk, key, sizeof(psk));   // parseChannelSpec zero-pads the 16-byte form
  psk_len = len;
  chan_hash = hash;
  save_flag.markDirty();
  return true;
}

void ChatBot::clearChannel() {
  cancelPending();
  if (psk_len == 0) return;
  memset(chan_name, 0, sizeof(chan_name));
  memset(psk, 0, sizeof(psk));
  psk_len = 0;
  chan_hash = 0;
  save_flag.markDirty();
}

int ChatBot::appendChannelByHash(const uint8_t* hash, mesh::GroupChannel dest[],
                                 int max_matches, int filled) {
  if (!enabled || psk_len == 0) return 0;
  return appendKeyedChannel(hash, psk, chan_hash, dest, max_matches, filled);
}

// ---------------------------------------------------------------- matching


// Every alias must be the whole (trimmed) message. A substring match would
// answer other bots' traffic when a name like W0RMT happens to contain "mt".
static BotReply classify(const char* text) {
  if (strcmp(text, "ping") == 0) return BOT_PING;
  if (strcmp(text, "help") == 0 || strcmp(text, "h") == 0) return BOT_HELP;
  if (strcmp(text, "test") == 0 || strcmp(text, "path") == 0 || strcmp(text, "mt") == 0 ||
      strcmp(text, "t") == 0 || strcmp(text, "p") == 0 || strcmp(text, "m") == 0) {
    return BOT_PATH;
  }
  return BOT_NONE;
}

// A sender name is an unauthenticated display label, not an identity.
// Apps only treat "@[name]" as a mention when the name matches exactly, so
// the name is kept whole, emoji and all (UTF-8 bytes pass through); only
// control bytes go. `out` holds BOT_SENDER_MAX + 1 bytes.
static void sanitizeSender(const char* in, char* out) {
  size_t n = 0;
  for (const char* p = in; *p && n < BOT_SENDER_MAX; p++) {
    unsigned char c = (unsigned char)*p;
    if (c < 0x20 || c == 0x7f) continue;
    if (c == ' ' && n == 0) continue;
    out[n++] = (char)c;
  }
  // never end inside a multi-byte character
  size_t k = n;
  while (k > 0 && ((unsigned char)out[k - 1] & 0xC0) == 0x80) k--;   // continuation bytes
  if (k > 0 && ((unsigned char)out[k - 1] & 0x80)) {
    unsigned char lead = (unsigned char)out[k - 1];
    size_t need = (lead & 0xE0) == 0xC0 ? 2 : (lead & 0xF0) == 0xE0 ? 3 : (lead & 0xF8) == 0xF0 ? 4 : 0;
    n = (need == 0 || (k - 1) + need > n) ? k - 1 : (k - 1) + need;   // cut character: drop it
  } else {
    n = k;   // ASCII end, or stray continuation bytes with no lead
  }
  while (n && out[n - 1] == ' ') n--;
  out[n] = 0;
  if (n == 0) strcpy(out, "anon");
}

// Plain-ASCII short form for the display.
static void displaySender(const char* in, char* out, size_t cap) {
  size_t n = 0;
  for (const char* p = in; *p && n + 1 < cap; p++) {
    unsigned char c = (unsigned char)*p;
    if (c < 0x20 || c > 0x7e) continue;
    if (c == ' ' && (n == 0 || out[n - 1] == ' ')) continue;
    out[n++] = (char)c;
  }
  while (n && out[n - 1] == ' ') n--;
  out[n] = 0;
  if (n == 0) snprintf(out, cap, "anon");
}

// One hex group per hop, sized by the sender's path hash size. An empty path
// is "direct". A long list goes through CliBuf's marked cut.
void ChatBot::hopLabel(const uint8_t* hop, uint8_t len, char* out, size_t out_sz) const {
  if (len == 0) { snprintf(out, out_sz, "direct"); return; }
  if (opts & BOT_OPT_NAMES) {
    const char* nm = names.lookup(hop, len);
    if (nm) { snprintf(out, out_sz, "%s", nm); return; }
  }
  static const char hex[] = "0123456789ABCDEF";
  size_t n = 0;
  for (uint8_t k = 0; k < len && n + 2 < out_sz; k++) {
    out[n++] = hex[hop[k] >> 4];
    out[n++] = hex[hop[k] & 0x0F];
  }
  out[n] = 0;
}

// The path as hex groups ("1A2B 5438"), or with names on, names where known
// joined by " > " ("Downtown > 5438 > Ridge Top"). A long path goes through
// CliBuf's marked cut.
void ChatBot::appendPath(CliBuf& buf, const mesh::Packet* pkt) const {
  uint8_t size = pkt->getPathHashSize();
  uint8_t bytes = pkt->getPathByteLen();
  if (bytes == 0) { buf.addStr("direct"); return; }
  if (bytes > MAX_PATH_SIZE) bytes = MAX_PATH_SIZE;
  const bool named = (opts & BOT_OPT_NAMES) && names.count() > 0;
  const char* sep = named ? " > " : " ";
  char path[BOT_TEXT_MAX + 1];
  size_t n = 0;
  for (uint8_t i = 0; i + size <= bytes && n + 1 < sizeof(path); i += size) {
    char label[RNAMES_NAME_MAX + 8];
    hopLabel(&pkt->path[i], size, label, sizeof(label));
    int w = snprintf(path + n, sizeof(path) - n, "%s%s", i ? sep : "", label);
    if (w < 0) break;
    n += (size_t)w;
    if (n >= sizeof(path)) { n = sizeof(path) - 1; break; }
  }
  path[n] = 0;
  buf.addCut(path, n + 1);
}

// " snr 6.25" style, last-hop SNR in dB. The radio reports quarter-dB steps;
// integer math keeps this free of printf float support and of "-0.0".
static void appendSnr(CliBuf& buf, const mesh::Packet* pkt) {
  int q = pkt->_snr;                  // SNR * 4
  const char* sign = q < 0 ? "-" : "";
  unsigned a = (unsigned)(q < 0 ? -q : q);
  unsigned whole = a / 4, frac = (a % 4) * 25;   // .00 .25 .50 .75
  if (frac == 0) buf.add(" snr %s%u", sign, whole);
  else if (frac % 10 == 0) buf.add(" snr %s%u.%u", sign, whole, frac / 10);
  else buf.add(" snr %s%u.%02u", sign, whole, frac);
}

// ---------------------------------------------------------------- receive

void ChatBot::onGroupData(const mesh::Packet* pkt, uint8_t type,
                          const mesh::GroupChannel& channel, const uint8_t* data, size_t len,
                          const RegionEntry* region, const char* node_name) {
  (void)region;
  if (!enabled || psk_len == 0) return;                    // fork-wide off-path gate
  if (type != PAYLOAD_TYPE_GRP_TXT || len < 6 || send == NULL) return;
  if ((data[4] >> 2) != TXT_TYPE_PLAIN) return;
  if (memcmp(psk, channel.secret, sizeof(psk)) != 0) return;  // hash collision guard

  char sender[BOT_SENDER_MAX + 1], text[BOT_TEXT_MAX + 1];
  bool has_text = false, has_sender = false;
  size_t parsed_len = 0;
  parseGroupText(data, len, sender, sizeof(sender), text, sizeof(text), &has_text, &has_sender,
                 &parsed_len);
  if (!has_text || text[0] == 0) return;

  // Yield: another bot already answered the request we are about to answer.
  // Its reply mentions the same sender, so ours would only add airtime.
  if (pending.active && (opts & BOT_OPT_YIELD) && pending.mention[0] &&
      strstr(text, pending.mention) != NULL) {
    cancelPending();
    yielded++;
    budget_credit_ms += budgetCost();   // never sent: give the budget back
    if (budget_credit_ms > BOT_BUDGET_WINDOW_MS) budget_credit_ms = BOT_BUDGET_WINDOW_MS;
    return;
  }

  const uint32_t now = millis();
  if (pending.active) return;                              // one reply in flight
  if (has_replied && (uint32_t)(now - last_reply_ms) < BOT_MIN_INTERVAL_MS) return;
  if (parsed_len >= 23) return;   // too long to be a whole-message alias

  // parseGroupText() trims leading space only when the body has a sender
  // prefix, so trim both ends here: an alias is a command, not a word inside
  // a message.
  size_t start = 0, end = strlen(text);
  while (start < end && isspace((unsigned char)text[start])) start++;
  while (end > start && isspace((unsigned char)text[end - 1])) end--;
  for (size_t i = start; i < end; i++) text[i] = (char)tolower((unsigned char)text[i]);
  text[end] = 0;

  BotReply kind = classify(text + start);
  if (kind == BOT_NONE && trigger[0] && strcmp(text + start, trigger) == 0) kind = BOT_PATH;
  // "path" (and "p") always get the hop list; "test" and its other aliases
  // get the summary only unless `bot test full` is set.
  const bool wants_path = strcmp(text + start, "path") == 0 || strcmp(text + start, "p") == 0;
  const bool brief = kind == BOT_PATH && !wants_path && !(opts2 & BOT_OPT2_TEST_FULL);
  if (kind == BOT_NONE) return;

  if (kind == BOT_PATH && max_hops && pkt->getPathHashCount() > max_hops) { too_far++; return; }

  const uint32_t who = senderHash(has_sender ? sender : "");
  if (senderCooling(who, now)) { cooled++; return; }

  // Airtime budget, last: only a reply we would otherwise send spends it.
  if (budget) {
    budgetRefill(now);
    if (budget_credit_ms < budgetCost()) { capped++; return; }
    budget_credit_ms -= budgetCost();
  }

  char reply[BOT_TEXT_MAX + 1];
  char from[BOT_SENDER_MAX + 1];
  sanitizeSender(sender, from);
  if (kind == BOT_HELP) {
    if (trigger[0]) snprintf(reply, sizeof(reply), "Commands: ping, test, path, %s", trigger);
    else snprintf(reply, sizeof(reply), "Commands: ping, test, path");
  } else {
    const char* nm = name[0] ? name : (node_name && node_name[0] ? node_name : "bot");
    CliBuf buf(reply, sizeof(reply));
    buf.add("%s: @[%s]", nm, from);
    if (kind == BOT_PATH) buf.add(" %uh", (unsigned)pkt->getPathHashCount());
    if (opts & BOT_OPT_SNR) appendSnr(buf, pkt);
    if (kind == BOT_PATH && !brief) {
      buf.addStr("\n");
      appendPath(buf, pkt);
    }
  }

  // Wake the display now, while the reply waits out its delay: powering a
  // display up at the instant the radio starts to transmit can disturb the
  // transmission.
  if (kind != BOT_HELP && !(opts2 & BOT_OPT2_SCREEN_OFF)) screen_wake = true;

  pending.active = true;
  pending.due_ms = now + (jitter ? jitter(ctx) : BOT_REPLY_DELAY_MIN_MS);
  pending.profile = 0;   // stock MeshCore has one radio profile
  pending.len = (uint16_t)strlen(reply);
  memcpy(pending.text, reply, pending.len + 1);
  // Other bots mention the raw sender label; compare a prefix of it so a long
  // or truncated name still matches. No sender label, no yield.
  pending.mention[0] = 0;
  if (has_sender && sender[0]) {
    snprintf(pending.mention, sizeof(pending.mention), "@[%.*s", BOT_NAME_MAX, sender);
  }
  pkt->calculatePacketHash(pending.pkt_hash);
  pending.kind = (uint8_t)kind;
  pending.brief = brief;
  {
    const char* nm = name[0] ? name : (node_name && node_name[0] ? node_name : "bot");
    snprintf(pending.head, sizeof(pending.head), "%s: @[%s]", nm, from);
    snprintf(pending.name, sizeof(pending.name), "%s: ", nm);
  }
  displaySender(from, pending.sender, sizeof(pending.sender));
  pending.sender_loc = false;
  if (has_sender && sender[0]) {
    const uint32_t h = nameHash(sender);
    for (const SenderLoc& x : sender_locs) {
      if (x.used && x.name_hash == h) {
        pending.sender_loc = true;
        pending.sender_lat = x.lat;
        pending.sender_lon = x.lon;
        break;
      }
    }
  }
  memcpy(&pending.req_ts, data, 4);
  pending.rx_ms = now;
  pending.snr_q = pkt->_snr;
  pending.hash_size = pkt->getPathHashSize();
  pending.path_bytes = pkt->getPathByteLen() > MAX_PATH_SIZE ? MAX_PATH_SIZE : pkt->getPathByteLen();
  memcpy(pending.path, pkt->path, pending.path_bytes);
  pending.prev_reply_ms = last_reply_ms;
  pending.prev_has_replied = has_replied;
  last_reply_ms = now;
  has_replied = true;
  noteSender(who, now);
}

// ---------------------------------------------------------------- persistence

// Both record versions share the first 56 bytes, so one check covers the
// common fields; v2 adds the option tail.
static bool botCommonValid(const uint8_t* raw, uint8_t want_version) {
  const BotCfgRecordV1& rec = *(const BotCfgRecordV1*)raw;
  if (memcmp(rec.magic, BOT_CFG_MAGIC, 4) != 0) return false;
  if (rec.version != want_version) return false;
  if (rec.psk_len != 0 && rec.psk_len != 16 && rec.psk_len != 32) return false;
  return memchr(rec.name, 0, sizeof(rec.name)) != NULL;
}

// Read one whole record file (any version) into `raw`. Returns the payload
// size when the size, version, fields and CRC all check out, else 0.
static size_t botReadRecord(File& f, uint8_t* raw /* >= BOT_CFG_RECORD_BYTES + 1 */) {
  size_t n = 0;
  while (n < BOT_CFG_RECORD_BYTES + 1) {
    int got = f.read(raw + n, BOT_CFG_RECORD_BYTES + 1 - n);
    if (got <= 0) break;
    n += (size_t)got;
  }
  size_t payload;
  uint8_t version;
  if (n == BOT_CFG_RECORD_BYTES) { payload = BOT_CFG_PAYLOAD_BYTES; version = BOT_CFG_VERSION; }
  else if (n == BOT_CFG_V4_RECORD_BYTES) { payload = BOT_CFG_V4_PAYLOAD_BYTES; version = 4; }
  else if (n == BOT_CFG_V3_RECORD_BYTES) { payload = BOT_CFG_V3_PAYLOAD_BYTES; version = 3; }
  else if (n == BOT_CFG_V2_RECORD_BYTES) { payload = BOT_CFG_V2_PAYLOAD_BYTES; version = 2; }
  else if (n == BOT_CFG_V1_RECORD_BYTES) { payload = BOT_CFG_V1_PAYLOAD_BYTES; version = 1; }
  else return 0;   // short, long, or trailing bytes
  if (!botCommonValid(raw, version)) return 0;
  uint16_t crc;
  memcpy(&crc, raw + payload, sizeof(crc));
  if (crc != crc16_ccitt(raw, payload)) return 0;
  if (version >= 2) {
    const BotCfgRecordV2& rec = *(const BotCfgRecordV2*)raw;   // v3 shares the v2 prefix
    if (rec.cooldown_s > BOT_COOLDOWN_MAX_S) return 0;
  }
  if (version >= 3) {
    const BotCfgRecordV3& rec = *(const BotCfgRecordV3*)raw;   // v4 shares the v3 prefix
    if (memchr(rec.trigger, 0, sizeof(rec.trigger)) == NULL) return 0;
    if (rec.trigger[0] && !validTrigger(rec.trigger)) return 0;
  }
  if (version >= 4) {
    const BotCfgRecordV4& rec = *(const BotCfgRecordV4*)raw;   // v5 shares the v4 prefix
    if (rec.budget > BOT_BUDGET_MAX || rec.max_hops > BOT_MAXHOPS_MAX) return 0;
  }
  if (version == BOT_CFG_VERSION) {
    const BotCfgRecord& rec = *(const BotCfgRecord*)raw;
    if (memchr(rec.chan_name, 0, sizeof(rec.chan_name)) == NULL) return 0;
    if (rec.chan_name[0] && rec.chan_name[0] != '#') return 0;
  }
  return payload;
}

static bool botWriteFile(File& f, void* ctx) {
  const ChatBot& bot = *(const ChatBot*)ctx;
  BotCfgRecord rec;
  memset(&rec, 0, sizeof(rec));
  memcpy(rec.magic, BOT_CFG_MAGIC, 4);
  rec.version = BOT_CFG_VERSION;
  rec.enabled = bot.isEnabled() ? 1 : 0;
  memcpy(rec.name, bot.getName(), sizeof(rec.name));
  rec.psk_len = bot.getPskLen();
  memcpy(rec.psk, bot.getPsk(), sizeof(rec.psk));
  rec.opts = bot.getOptions();
  rec.opts2 = bot.getOptions2();
  rec.cooldown_s = bot.getCooldown();
  memcpy(rec.trigger, bot.getTrigger(), sizeof(rec.trigger));
  rec.budget = bot.getBudget();
  rec.max_hops = bot.getMaxHops();
  memcpy(rec.chan_name, bot.getChanName(), sizeof(rec.chan_name));
  uint16_t crc = crc16_ccitt((const uint8_t*)&rec, sizeof(rec));
  return f.write((const uint8_t*)&rec, sizeof(rec)) == sizeof(rec)
      && f.write((const uint8_t*)&crc, sizeof(crc)) == sizeof(crc);
}

static bool botValidateFile(File& f, void* ctx) {
  (void)ctx;
  uint8_t raw[BOT_CFG_RECORD_BYTES + 1];
  return botReadRecord(f, raw) != 0;
}

void ChatBot::save(FILESYSTEM* fs) {
  if (saveStaged(fs, BOT_CFG_FILE, botWriteFile, this,
                 botValidateFile, NULL, botValidateFile, NULL)) {
    save_flag.clear();
  } else {
    save_flag.retryLater();
  }
}

void ChatBot::load(FILESYSTEM* fs) {
  resetToDefaults();
  char path[64];
  PersistLoadSource src = chooseConfigToLoad(fs, BOT_CFG_FILE, botValidateFile, NULL,
                                             path, sizeof(path));
  if (src == PERSIST_LOAD_NONE) return;
  File file = fsOpenRead(fs, path);
  if (!file) return;
  uint8_t raw[BOT_CFG_RECORD_BYTES + 1];
  size_t payload = botReadRecord(file, raw);
  file.close();
  if (payload == 0) return;

  const BotCfgRecordV1& common = *(const BotCfgRecordV1*)raw;
  enabled = (common.enabled == 1);
  memcpy(name, common.name, sizeof(name));
  psk_len = common.psk_len;
  memcpy(psk, common.psk, sizeof(psk));
  if (psk_len) mesh::Utils::sha256(&chan_hash, 1, psk, psk_len);
  if (payload >= BOT_CFG_V2_PAYLOAD_BYTES) {
    const BotCfgRecordV2& rec = *(const BotCfgRecordV2*)raw;
    opts = rec.opts & BOT_OPT_ALL;
    cooldown_s = rec.cooldown_s;
  }
  if (payload >= BOT_CFG_V3_PAYLOAD_BYTES) {
    const BotCfgRecordV3& rec = *(const BotCfgRecordV3*)raw;
    memcpy(trigger, rec.trigger, sizeof(trigger));
    opts2 = rec.opts2 & BOT_OPT2_ALL;
  }
  if (payload >= BOT_CFG_V4_PAYLOAD_BYTES) {
    const BotCfgRecordV4& rec = *(const BotCfgRecordV4*)raw;
    budget = rec.budget;
    max_hops = rec.max_hops;
  }
  if (payload == BOT_CFG_PAYLOAD_BYTES) {
    const BotCfgRecord& rec = *(const BotCfgRecord*)raw;
    memcpy(chan_name, rec.chan_name, sizeof(chan_name));
  } else {
    save_flag.markDirty();   // upgrade an older record in place; new fields keep defaults
  }
  if (src == PERSIST_LOAD_RECOVERED) save_flag.markDirty();
}

// ---------------------------------------------------------------- CLI

void botCLI(ChatBot& bot, const char* command, char* reply) {
  // "chan " + 64 hex digits is 69 bytes, so the scratch must hold at least
  // that plus the quoting/whitespace cliPrepare() may hand us.
  char scratch[96];
  if (!cliPrepare(command, scratch, sizeof(scratch), reply)) return;
  char* p = scratch;
  char* verb = nextToken(&p);
  if (verb == NULL) {
    const char* nm = bot.getName()[0] ? bot.getName() : "(node)";
    char chan[16];
    if (bot.getPskLen()) snprintf(chan, sizeof(chan), "h=%02X", bot.getChanHash());
    else strcpy(chan, "(none)");
    snprintf(reply, CLI_REPLY_MAX,
             "bot: %s, name %s, chan %s, trigger %s, layout %s, snr %s, heard %s, names %s, yield %s, time %s, cooldown %us",
             bot.isEnabled() ? "on" : "off", nm, chan,
             bot.getTrigger()[0] ? bot.getTrigger() : "(none)",
             bot.hasOption(BOT_OPT_SPLIT) ? "split" : "compact",
             bot.hasOption(BOT_OPT_SNR) ? "on" : "off", bot.hasOption(BOT_OPT_HEARD) ? "on" : "off",
             bot.hasOption(BOT_OPT_NAMES) ? "on" : "off", bot.hasOption(BOT_OPT_YIELD) ? "on" : "off",
             bot.hasOption(BOT_OPT_TIME) ? "on" : "off",
             (unsigned)bot.getCooldown());
    return;
  }

  if (strcmp(verb, "on") == 0 || strcmp(verb, "off") == 0) {
    if (!cliNoExtra(p, reply, "Err - usage: bot on|off")) return;
    bool on = (verb[1] == 'n');
    bot.setEnabled(on);
    snprintf(reply, CLI_REPLY_MAX, "OK - bot %s", on ? "on" : "off");
  } else if (strcmp(verb, "name") == 0) {
    char* arg = nextToken(&p);
    if (!cliNoExtra(p, reply, "Err - usage: bot name [<text>]")) return;
    if (arg == NULL) {
      bot.setName(NULL);
    } else {
      size_t n = strlen(arg);
      if (n < 1 || n > BOT_NAME_MAX) {
        snprintf(reply, CLI_REPLY_MAX, "Err - name must be 1..16 chars");
        return;
      }
      bot.setName(arg);
    }
    strcpy(reply, "OK - name set");
  } else if (strcmp(verb, "chan") == 0) {
    char* arg = nextToken(&p);
    const char* usage = "Err - usage: chan #<name>|<psk-hex> | chan off";
    if (!cliNoExtra(p, reply, usage)) return;
    if (arg == NULL || strcmp(arg, "off") == 0) {
      bot.clearChannel();
      strcpy(reply, "OK - chan cleared");
    } else {
      if (arg[0] == '#') {
        size_t n = strlen(arg);
        if (n < 2 || n > 15 || !validChannelName(arg)) {
          snprintf(reply, CLI_REPLY_MAX, "Err - chan name must be 1..15 chars");
          return;
        }
      }
      if (!bot.setChannel(arg)) {
        snprintf(reply, CLI_REPLY_MAX, "Err - psk must be 32 or 64 hex digits");
        return;
      }
      snprintf(reply, CLI_REPLY_MAX, "OK - chan h=%02X", bot.getChanHash());
    }
  } else if (strcmp(verb, "layout") == 0) {
    char* arg = nextToken(&p);
    const char* usage = "Err - usage: bot layout split|compact";
    if (!cliNoExtra(p, reply, usage)) return;
    if (arg == NULL || (strcmp(arg, "split") != 0 && strcmp(arg, "compact") != 0)) { strcpy(reply, usage); return; }
    bot.setOption(BOT_OPT_SPLIT, arg[0] == 's');
    snprintf(reply, CLI_REPLY_MAX, "OK - layout %s", arg);
  } else if (strcmp(verb, "stats") == 0) {
    if (!cliNoExtra(p, reply, "Err - usage: bot stats")) return;
    snprintf(reply, CLI_REPLY_MAX, "bot stats: answered %lu (%lu all), yielded %lu, cooled %lu, capped %lu, too far %lu, repeater names %d",
             (unsigned long)bot.getAnsweredBoot(), (unsigned long)bot.getAnsweredTotal(),
             (unsigned long)bot.getYielded(), (unsigned long)bot.getCooled(),
             (unsigned long)bot.getCapped(), (unsigned long)bot.getTooFar(),
             bot.getNames().count());
  } else if (strcmp(verb, "snr") == 0 || strcmp(verb, "yield") == 0 || strcmp(verb, "heard") == 0 ||
             strcmp(verb, "names") == 0 || strcmp(verb, "time") == 0) {
    const uint8_t bit = verb[0] == 's' ? BOT_OPT_SNR : verb[0] == 'y' ? BOT_OPT_YIELD
                      : verb[0] == 'h' ? BOT_OPT_HEARD : verb[0] == 'n' ? BOT_OPT_NAMES : BOT_OPT_TIME;
    char* arg = nextToken(&p);
    char usage[40];
    snprintf(usage, sizeof(usage), "Err - usage: bot %s on|off", verb);
    if (!cliNoExtra(p, reply, usage)) return;
    if (arg == NULL || (strcmp(arg, "on") != 0 && strcmp(arg, "off") != 0)) {
      strcpy(reply, usage);
      return;
    }
    const bool on = arg[1] == 'n';
    bot.setOption(bit, on);
    snprintf(reply, CLI_REPLY_MAX, "OK - %s %s", verb, on ? "on" : "off");
  } else if (strcmp(verb, "opts") == 0) {
    if (!cliNoExtra(p, reply, "Err - usage: bot opts")) return;
    snprintf(reply, CLI_REPLY_MAX, "bot opts: dist %s, screen %s, units %s, budget %u, maxhops %u, chan %s, test %s",
             bot.hasOption2(BOT_OPT2_DIST_OFF) ? "off" : "on",
             bot.hasOption2(BOT_OPT2_SCREEN_OFF) ? "off" : "on", bot.hasOption2(BOT_OPT2_KM) ? "km" : "mi",
             (unsigned)bot.getBudget(), (unsigned)bot.getMaxHops(),
             bot.getChanName()[0] ? bot.getChanName() : bot.getPskLen() ? "(key)" : "(none)",
             bot.hasOption2(BOT_OPT2_TEST_FULL) ? "full" : "brief");
  } else if (strcmp(verb, "dist") == 0 || strcmp(verb, "screen") == 0) {
    const uint8_t bit = verb[0] == 'd' ? BOT_OPT2_DIST_OFF : BOT_OPT2_SCREEN_OFF;
    char* arg = nextToken(&p);
    char usage[40];
    snprintf(usage, sizeof(usage), "Err - usage: bot %s on|off", verb);
    if (!cliNoExtra(p, reply, usage)) return;
    if (arg == NULL || (strcmp(arg, "on") != 0 && strcmp(arg, "off") != 0)) { strcpy(reply, usage); return; }
    const bool on = arg[1] == 'n';
    bot.setOption2(bit, !on);   // stored as "off" switches
    snprintf(reply, CLI_REPLY_MAX, "OK - %s %s", verb, on ? "on" : "off");
  } else if (strcmp(verb, "budget") == 0 || strcmp(verb, "maxhops") == 0) {
    const bool is_budget = verb[0] == 'b';
    const unsigned top = is_budget ? BOT_BUDGET_MAX : BOT_MAXHOPS_MAX;
    char usage[72];
    snprintf(usage, sizeof(usage), is_budget ? "Err - usage: bot budget <0..%u replies per 10 min, 0 = no limit>"
                                             : "Err - usage: bot maxhops <0..%u, 0 = any distance>", top);
    char* arg = nextToken(&p);
    if (!cliNoExtra(p, reply, usage)) return;
    if (arg == NULL || arg[0] == 0 || strlen(arg) > 2) { strcpy(reply, usage); return; }
    unsigned v = 0;
    for (const char* c = arg; *c; c++) {
      if (*c < '0' || *c > '9') { strcpy(reply, usage); return; }
      v = v * 10 + (unsigned)(*c - '0');
    }
    if (v > top) { strcpy(reply, usage); return; }
    if (is_budget) bot.setBudget((uint8_t)v); else bot.setMaxHops((uint8_t)v);
    snprintf(reply, CLI_REPLY_MAX, "OK - %s %u", verb, v);
  } else if (strcmp(verb, "log") == 0) {
    char* arg = nextToken(&p);
    const char* usage = "Err - usage: bot log [<1..20>]";
    if (!cliNoExtra(p, reply, usage)) return;
    if (arg == NULL) { bot.formatLog(reply, CLI_REPLY_MAX); return; }
    int v = 0;
    for (const char* c = arg; *c; c++) {
      if (*c < '0' || *c > '9' || v > 99) { strcpy(reply, usage); return; }
      v = v * 10 + (*c - '0');
    }
    if (v < 1 || v > BOT_LOG_SIZE) { strcpy(reply, usage); return; }
    if (!bot.formatLogEntry(v, reply, CLI_REPLY_MAX)) snprintf(reply, CLI_REPLY_MAX, "bot log: no entry %d", v);
  } else if (strcmp(verb, "test") == 0) {
    char* arg = nextToken(&p);
    const char* usage = "Err - usage: bot test brief|full";
    if (!cliNoExtra(p, reply, usage)) return;
    if (arg == NULL || (strcmp(arg, "brief") != 0 && strcmp(arg, "full") != 0)) { strcpy(reply, usage); return; }
    bot.setOption2(BOT_OPT2_TEST_FULL, arg[0] == 'f');
    snprintf(reply, CLI_REPLY_MAX, "OK - test %s", arg);
  } else if (strcmp(verb, "units") == 0) {
    char* arg = nextToken(&p);
    const char* usage = "Err - usage: bot units mi|km";
    if (!cliNoExtra(p, reply, usage)) return;
    if (arg == NULL || (strcmp(arg, "mi") != 0 && strcmp(arg, "km") != 0)) { strcpy(reply, usage); return; }
    bot.setOption2(BOT_OPT2_KM, arg[0] == 'k');
    snprintf(reply, CLI_REPLY_MAX, "OK - units %s", arg);
  } else if (strcmp(verb, "trigger") == 0) {
    char* arg = nextToken(&p);
    const char* usage = "Err - usage: bot trigger [<word>] (1..15 chars, no spaces)";
    if (!cliNoExtra(p, reply, usage)) return;
    if (arg == NULL || strcmp(arg, "off") == 0) {
      bot.setTrigger(NULL);
      strcpy(reply, "OK - trigger cleared");
    } else if (!bot.setTrigger(arg)) {
      strcpy(reply, usage);
    } else {
      snprintf(reply, CLI_REPLY_MAX, "OK - trigger %s", bot.getTrigger());
    }
  } else if (strcmp(verb, "cooldown") == 0) {
    char* arg = nextToken(&p);
    const char* usage = "Err - usage: bot cooldown <0..3600 s>";
    if (!cliNoExtra(p, reply, usage)) return;
    if (arg == NULL || arg[0] == 0 || strlen(arg) > 4) { strcpy(reply, usage); return; }
    unsigned v = 0;
    for (const char* c = arg; *c; c++) {
      if (*c < '0' || *c > '9') { strcpy(reply, usage); return; }
      v = v * 10 + (unsigned)(*c - '0');
    }
    if (v > BOT_COOLDOWN_MAX_S) { strcpy(reply, usage); return; }
    bot.setCooldown((uint16_t)v);
    snprintf(reply, CLI_REPLY_MAX, "OK - cooldown %us", v);
  } else {
    snprintf(reply, CLI_REPLY_MAX, "Err - usage: on|off|name|chan|trigger|test|layout|snr|heard|names|yield|time|dist|screen|units|cooldown|budget|maxhops|opts|log|stats");
  }
}

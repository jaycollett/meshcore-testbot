// ChatBot.cpp — see ChatBot.h for the wiring contract and BOT.md for behaviour.

#include "ChatBot.h"
#include "CliUtil.h"
#include "KeyedChannel.h"
#include <ctype.h>
#include <helpers/TxtDataHelpers.h>   // TXT_TYPE_PLAIN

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
  cooldown_s = BOT_DEFAULT_COOLDOWN_S;
  memset(trigger, 0, sizeof(trigger));
  memset(&pending, 0, sizeof(pending));
  memset(recent, 0, sizeof(recent));
  yielded = 0;
  cooled = 0;
  // ctx/send/jitter are wiring, not config state: a load() must not clear them
  save_flag.reset();
}

void ChatBot::begin(FILESYSTEM* fs, void* ctx, SendFn send, JitterFn jitter) {
  // wiring is injected first: load() may decide the config needs a repair save
  this->ctx = ctx;
  this->send = send;
  this->jitter = jitter;
  load(fs);
}

void ChatBot::loop(FILESYSTEM* fs) {
  tick();
  if (save_flag.due()) save(fs);
}

void ChatBot::cancelPending() {
  pending.active = false;
}

void ChatBot::tick() {
  if (!pending.active) return;
  if ((int32_t)(millis() - pending.due_ms) < 0) return;
  pending.active = false;
  if (!enabled || psk_len == 0 || send == NULL) return;
  if (!send(ctx, psk, chan_hash, pending.profile, 0, pending.text, pending.len)) {
    // a failed send leaves no rate state behind
    last_reply_ms = pending.prev_reply_ms;
    has_replied = pending.prev_has_replied;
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
  if (len == psk_len && hash == chan_hash && memcmp(psk, key, sizeof(psk)) == 0) return true;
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

enum BotReply { BOT_NONE, BOT_PING, BOT_HELP, BOT_PATH };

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
static void sanitizeSender(const char* in, char* out) {
  size_t n = 0;
  for (const char* p = in; *p; p++) {
    unsigned char c = (unsigned char)*p;
    if (c >= 0x20 && c <= 0x7e && (n > 0 || c != ' ')) {
      if (n < BOT_NAME_MAX) out[n++] = (char)c;
    }
  }
  while (n && out[n - 1] == ' ') n--;
  out[n] = 0;
  if (n == 0) strcpy(out, "anon");
}

// One hex group per hop, sized by the sender's path hash size. An empty path
// is "direct". A long list goes through CliBuf's marked cut.
static void appendPath(CliBuf& buf, const mesh::Packet* pkt) {
  uint8_t size = pkt->getPathHashSize();
  uint8_t bytes = pkt->getPathByteLen();
  if (bytes == 0) { buf.addStr("direct"); return; }
  if (bytes > MAX_PATH_SIZE) bytes = MAX_PATH_SIZE;
  static const char hex[] = "0123456789ABCDEF";
  char path[BOT_TEXT_MAX + 1];
  size_t n = 0;
  for (uint8_t i = 0; i < bytes && n + 3 < sizeof(path); i++) {
    if (i && i % size == 0) path[n++] = ' ';
    path[n++] = hex[pkt->path[i] >> 4];
    path[n++] = hex[pkt->path[i] & 0x0F];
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

  char sender[24], text[BOT_TEXT_MAX + 1];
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
  if (kind == BOT_NONE) return;

  const uint32_t who = senderHash(has_sender ? sender : "");
  if (senderCooling(who, now)) { cooled++; return; }

  char reply[BOT_TEXT_MAX + 1];
  char from[BOT_NAME_MAX + 1];
  sanitizeSender(sender, from);
  if (kind == BOT_HELP) {
    if (trigger[0]) snprintf(reply, sizeof(reply), "Commands: ping, test, %s", trigger);
    else snprintf(reply, sizeof(reply), "Commands: ping, test");
  } else {
    const char* nm = name[0] ? name : (node_name && node_name[0] ? node_name : "bot");
    CliBuf buf(reply, sizeof(reply));
    buf.add("%s: @[%s]", nm, from);
    if (kind == BOT_PATH) buf.add(" %uh", (unsigned)pkt->getPathHashCount());
    if (opts & BOT_OPT_SNR) appendSnr(buf, pkt);
    if (kind == BOT_PATH) {
      buf.addStr("\n");
      appendPath(buf, pkt);
    }
  }

  pending.active = true;
  pending.due_ms = now + (jitter ? jitter(ctx) : BOT_REPLY_DELAY_MIN_MS);
  pending.profile = pkt->getRxProfile();
  pending.len = (uint16_t)strlen(reply);
  memcpy(pending.text, reply, pending.len + 1);
  // Other bots mention the raw sender label; compare a prefix of it so a long
  // or truncated name still matches. No sender label, no yield.
  pending.mention[0] = 0;
  if (has_sender && sender[0]) {
    snprintf(pending.mention, sizeof(pending.mention), "@[%.*s", BOT_NAME_MAX, sender);
  }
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

// Read one whole record file (v1 or v2) into `raw`. Returns the payload size
// (56 or 60) when the size, version, fields and CRC all check out, else 0.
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
  if (version == BOT_CFG_VERSION) {
    const BotCfgRecord& rec = *(const BotCfgRecord*)raw;
    if (memchr(rec.trigger, 0, sizeof(rec.trigger)) == NULL) return 0;
    if (rec.trigger[0] && !validTrigger(rec.trigger)) return 0;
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
  rec.cooldown_s = bot.getCooldown();
  memcpy(rec.trigger, bot.getTrigger(), sizeof(rec.trigger));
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
    opts = rec.opts & (BOT_OPT_SNR | BOT_OPT_YIELD);
    cooldown_s = rec.cooldown_s;
  }
  if (payload == BOT_CFG_PAYLOAD_BYTES) {
    const BotCfgRecord& rec = *(const BotCfgRecord*)raw;
    memcpy(trigger, rec.trigger, sizeof(trigger));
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
             "bot: %s, name %s, chan %s, trigger %s, snr %s, yield %s, cooldown %us, yielded %lu, cooled %lu",
             bot.isEnabled() ? "on" : "off", nm, chan,
             bot.getTrigger()[0] ? bot.getTrigger() : "(none)",
             bot.hasOption(BOT_OPT_SNR) ? "on" : "off", bot.hasOption(BOT_OPT_YIELD) ? "on" : "off",
             (unsigned)bot.getCooldown(), (unsigned long)bot.getYielded(),
             (unsigned long)bot.getCooled());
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
  } else if (strcmp(verb, "snr") == 0 || strcmp(verb, "yield") == 0) {
    const bool is_snr = verb[0] == 's';
    char* arg = nextToken(&p);
    const char* usage = is_snr ? "Err - usage: bot snr on|off" : "Err - usage: bot yield on|off";
    if (!cliNoExtra(p, reply, usage)) return;
    if (arg == NULL || (strcmp(arg, "on") != 0 && strcmp(arg, "off") != 0)) {
      strcpy(reply, usage);
      return;
    }
    const bool on = arg[1] == 'n';
    bot.setOption(is_snr ? BOT_OPT_SNR : BOT_OPT_YIELD, on);
    snprintf(reply, CLI_REPLY_MAX, "OK - %s %s", verb, on ? "on" : "off");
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
    snprintf(reply, CLI_REPLY_MAX, "Err - usage: on|off|name|chan|trigger|snr|yield|cooldown");
  }
}

// ChatBot.h — fixed, reactive replies to test/ping chatter on one keyed channel.
// Fork-owned; see BOT.md for the behaviour and the mesh's bot-etiquette rules.
//
// The bot owns no radio, filesystem or RNG. MyMesh injects a send callback (the
// only place that builds a group packet) and a jitter callback (the only place
// with an RNG). Host tests drive the same three entry points with fakes:
// onGroupData(), appendChannelByHash() and botCLI().

#ifndef _CHAT_BOT_H
#define _CHAT_BOT_H

#include <Arduino.h>
#include <Mesh.h>
#include <helpers/IdentityStore.h>   // FILESYSTEM typedef
#include <helpers/RegionMap.h>
#include "ChatBotConfig.h"
#include "CliUtil.h"
#include "PersistUtil.h"
#include "RepeaterNames.h"
#include "GeoUtil.h"

class ChatBot {
public:
  // Compose nothing on air: MyMesh builds the group datagram from the text.
  // Returns true iff a packet was created and queued.
  //  ts_hint: the request's own timestamp plus the time since it arrived; the
  //           sender uses it when its clock was never set (0 = none).
  //  path_hash_size: flood with the requester's path hash size (1..3).
  using SendFn = bool (*)(void* ctx, const uint8_t* secret, uint8_t chan_hash,
                          uint8_t radio_profile, uint32_t delay_ms,
                          const char* text, size_t text_len,
                          uint32_t ts_hint, uint8_t path_hash_size);
  using JitterFn = uint32_t (*)(void* ctx);

private:
  bool enabled;
  char name[BOT_NAME_MAX + 1];
  uint8_t psk[32];
  uint8_t psk_len;
  uint8_t chan_hash;
  uint32_t last_reply_ms;   // wrap-safe millis() stamp of the last queued reply
  bool has_replied;         // a stamp of 0 is a valid time, so it needs its own flag
  uint8_t opts;             // BOT_OPT_* bits
  uint8_t opts2;            // BOT_OPT2_* bits
  uint16_t cooldown_s;      // per-sender window, 0 = off
  char trigger[BOT_TRIGGER_MAX + 1];   // extra word answered like "test", "" = none
  char chan_name[BOT_CHAN_NAME_MAX + 1];   // "#name" of a hashtag channel, "" for a key or none

  // One reply waits here for its jitter delay instead of going straight into
  // the outbound queue, so it can still be dropped if another bot answers the
  // same request first (BOT_OPT_YIELD). The global gate allows only one.
  struct Pending {
    bool active;
    uint32_t due_ms;
    uint8_t profile;
    uint16_t len;
    char text[BOT_TEXT_MAX + 1];
    char mention[BOT_NAME_MAX + 3];   // "@[" + sender prefix, "" = cannot yield
    uint32_t prev_reply_ms;           // gate state to restore if the send fails
    bool prev_has_replied;
    uint8_t pkt_hash[MAX_HASH_SIZE];  // identifies every copy of the request
    // split layout needs the raw facts, composed at send time
    uint8_t kind;                     // BotReply
    bool brief;                       // summary only: no hop list, no heard-via list
    char head[32 + BOT_SENDER_MAX + 8];  // "<name>: @[<sender>]" (the name may be a 31-char node name)
    char name[40];                    // "<name>: " (node names can be up to 31 chars)
    int8_t snr_q;
    uint8_t hash_size;
    uint8_t path_bytes;
    uint8_t path[MAX_PATH_SIZE];
    bool sender_loc;                  // the sender's location is known
    int32_t sender_lat, sender_lon;
    char sender[13];                  // plain ASCII, for the display and the log
    uint32_t req_ts;                  // sender's timestamp from the request
    uint32_t rx_ms;                   // millis() when the request arrived
  } pending;
  uint32_t tsHint() const;
  bool sendText(uint32_t delay_ms, const char* text, size_t len);

  struct HeardEntry { uint8_t hop[3]; uint8_t hop_len; int8_t snr_q; };
  // Copies of the pending request, one entry per distinct last hop, strongest
  // first. Returns the number of copies heard (0 when heard-via is off).
  int collectHeard(HeardEntry list[BOT_HEARD_RING], int* n_out) const;
  void sendSplit();

  // Every reception on the bot channel, duplicates included (they are seen
  // here before the mesh drops them), so a reply can list each route.
  struct Heard {
    uint8_t hash[MAX_HASH_SIZE];
    uint8_t hop[3];          // last path group, hop_len bytes; hop_len 0 = direct
    uint8_t hop_len;
    int8_t snr_q;            // SNR * 4
    bool used;
  };
  Heard heard[BOT_HEARD_RING];
  uint8_t heard_next;
  void appendHeard(char* out, size_t out_sz) const;

  // Where senders are, from their adverts (matched by name; RAM only).
  struct SenderLoc { uint32_t name_hash; int32_t lat, lon; uint32_t ms; bool used; };
  SenderLoc sender_locs[BOT_SENDER_LOCS];
  int32_t self_lat, self_lon;          // this node; 0,0 = not set

  // The located points of the pending request's route, in order:
  // idx 0 = sender, 1..hops = repeaters, hops+1 = this node.
  struct RoutePoint { uint8_t idx; int32_t lat, lon; };
  int collectRoute(RoutePoint pts[MAX_PATH_SIZE + 2], bool* complete) const;
  // "12.3mi", or "12.3mi+" (at least) when a point is unknown, into out ("" when fewer than two points are known)
  void formatDistance(char* out, size_t cap) const;

  // display: counters and the last few answered tests
  // newest first; the display shows the first few, `bot log` all of them
  struct LoggedTest {
    char sender[13];                   // plain ASCII, shortened
    uint8_t hops, hash_size, path_bytes, copies;
    int8_t snr_q;
    uint32_t ms;
    uint8_t path[BOT_LOG_PATH_BYTES];
    bool used;
  };
  LoggedTest test_log[BOT_LOG_SIZE];
  uint8_t pending_copies;              // routes the pending request arrived by

  // airtime budget (token bucket, in milliseconds of credit) and hop limit
  uint8_t budget;                      // replies per 10 min, 0 = no limit
  uint8_t max_hops;                    // 0 = any distance
  uint32_t budget_credit_ms, budget_seen_ms;
  uint32_t capped, too_far;            // triggers ignored by each (RAM only)
  uint32_t budgetCost() const { return budget ? BOT_BUDGET_WINDOW_MS / budget : 0; }
  void budgetRefill(uint32_t now);
  uint32_t answered_boot, answered_total, saved_total, stats_saved_ms;
  bool screen_wake;
  void noteAnswered();
  void loadStats(FILESYSTEM* fs);
  void saveStats(FILESYSTEM* fs);

  RepeaterNames names;
  void appendPath(CliBuf& buf, const mesh::Packet* pkt) const;
  // hex of a hop, or its learned name when BOT_OPT_NAMES is on
  void hopLabel(const uint8_t* hop, uint8_t len, char* out, size_t out_sz) const;

  struct RecentSender { uint32_t hash; uint32_t ms; bool used; };
  RecentSender recent[BOT_RECENT_SENDERS];
  uint32_t yielded;         // replies dropped because another bot answered (RAM only)
  uint32_t cooled;          // triggers ignored by the per-sender cooldown (RAM only)
  void* ctx;
  SendFn send;
  JitterFn jitter;
  LazySave save_flag;

  void resetToDefaults();
  void cancelPending();
  bool senderCooling(uint32_t hash, uint32_t now) const;
  void noteSender(uint32_t hash, uint32_t now);

public:
  ChatBot();

  void begin(FILESYSTEM* fs, void* ctx, SendFn send, JitterFn jitter);
  void loop(FILESYSTEM* fs);        // lazy dirty-save + tick()
  void tick();                      // send the pending reply once it is due
  void load(FILESYSTEM* fs);
  void save(FILESYSTEM* fs);

  // Receive hook, called below the battery gate and after the filter verdict.
  void onGroupData(const mesh::Packet* pkt, uint8_t type, const mesh::GroupChannel& channel,
                   const uint8_t* data, size_t len, const RegionEntry* region,
                   const char* node_name);

  // Pre-dedup receive hook (MyMesh::logRx): remember copies of group packets
  // on the bot channel. Cheap: only GRP_TXT with our channel hash is hashed.
  void onRawRx(const mesh::Packet* pkt);

  // A signature-verified repeater advert (MyMesh::onAdvertRecv).
  void onRepeaterAdvert(const uint8_t* pub_key, const char* name, int32_t lat = 0, int32_t lon = 0);
  // Any verified advert that carries a name and a location.
  void onLocatedAdvert(const char* name, int32_t lat, int32_t lon);
  void setSelfLocation(int32_t lat, int32_t lon) { self_lat = lat; self_lon = lon; }

  // Display support: fills up to `max` lines; returns the count (0 = bot off).
  // page 0: counter and recent tests; page 1: the last test's hops.
  int screenLines(char lines[][24], int max, int page = 0) const;

  // `bot log`: the summary list, or one entry (1 = newest) in detail.
  void formatLog(char* out, size_t cap) const;
  bool formatLogEntry(int n, char* out, size_t cap) const;

  const char* getChanName() const { return chan_name; }
  uint8_t getBudget() const { return budget; }
  uint8_t getMaxHops() const { return max_hops; }
  void setBudget(uint8_t n);
  void setMaxHops(uint8_t n);
  uint32_t getCapped() const { return capped; }
  uint32_t getTooFar() const { return too_far; }
  bool takeScreenWake() { bool w = screen_wake; screen_wake = false; return w; }
  uint32_t getAnsweredBoot() const { return answered_boot; }
  uint32_t getAnsweredTotal() const { return answered_total; }

  uint8_t getOptions2() const { return opts2; }
  bool hasOption2(uint8_t bit) const { return (opts2 & bit) != 0; }
  void setOption2(uint8_t bit, bool on);
  RepeaterNames& getNames() { return names; }

  // Keyed-channel supply for core's group decryption (fleet's contract).
  int appendChannelByHash(const uint8_t* hash, mesh::GroupChannel dest[],
                          int max_matches, int filled);

  bool isEnabled() const { return enabled; }
  void setEnabled(bool on);

  // CLI mutators. setName(NULL/"") clears; setChannel takes '#name' or hex.
  void setName(const char* n);
  bool setChannel(const char* value);
  void clearChannel();
  void setOption(uint8_t bit, bool on);
  void setCooldown(uint16_t seconds);
  bool setTrigger(const char* word);   // NULL/"" clears; false = invalid word

  // Read-only accessors for the persistence writer and the status line.
  const char* getName() const { return name; }
  uint8_t getPskLen() const { return psk_len; }
  const uint8_t* getPsk() const { return psk; }
  uint8_t getChanHash() const { return chan_hash; }
  uint8_t getOptions() const { return opts; }
  bool hasOption(uint8_t bit) const { return (opts & bit) != 0; }
  uint16_t getCooldown() const { return cooldown_s; }
  const char* getTrigger() const { return trigger; }
  bool hasPending() const { return pending.active; }
  uint32_t pendingDueMs() const { return pending.due_ms; }
  uint32_t getYielded() const { return yielded; }
  uint32_t getCooled() const { return cooled; }
};

void botCLI(ChatBot& bot, const char* command, char* reply);

#endif // _CHAT_BOT_H

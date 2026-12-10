// ChatBotConfig.h — tunables and persisted record for the simple_repeater chat
// bot. Fork-owned; see BOT.md for the user-facing behaviour.

#ifndef _CHAT_BOT_CONFIG_H
#define _CHAT_BOT_CONFIG_H

#include <stddef.h>
#include <stdint.h>

#define BOT_CFG_FILE          "/bot_cfg"
#define BOT_CFG_MAGIC         "BOTC"
#define BOT_CFG_VERSION       5   // v1 to v4 records still load
#define BOT_CHAN_NAME_MAX     15  // "#name", NUL not included

#define BOT_NAME_MAX          16   // reply name, NUL not included
#define BOT_TRIGGER_MAX       15   // custom trigger word, NUL not included

// One reply maximum per BOT_MIN_INTERVAL_MS; MyMesh owns the RNG that spaces
// the actual transmission inside BOT_REPLY_DELAY_*.
#ifndef BOT_MIN_INTERVAL_MS
#define BOT_MIN_INTERVAL_MS   5000
#endif
#ifndef BOT_REPLY_DELAY_MIN_MS
#define BOT_REPLY_DELAY_MIN_MS 1000
#endif
#ifndef BOT_REPLY_DELAY_MAX_MS
#define BOT_REPLY_DELAY_MAX_MS 3000
#endif

// Per-sender cooldown: the same sender name gets at most one reply per window.
// Runtime-settable (`bot cooldown <s>`); this is the default for new configs.
#ifndef BOT_DEFAULT_COOLDOWN_S
#define BOT_DEFAULT_COOLDOWN_S 30
#endif
#define BOT_COOLDOWN_MAX_S    3600
#define BOT_RECENT_SENDERS    8    // sender names remembered for the cooldown

// Option bits in the v2 record.
#define BOT_OPT_SNR           0x01 // append last-hop SNR to ping/test replies
#define BOT_OPT_YIELD         0x02 // drop a queued reply if another bot answers first
#define BOT_OPT_HEARD         0x04 // list every copy of the request heard (last hop + SNR)
#define BOT_OPT_NAMES         0x08 // show repeater names (learned from adverts) instead of hex
#define BOT_OPT_SPLIT         0x10 // two messages: a one-line summary, then one hop per line
#define BOT_OPT_TIME          0x20 // set the clock from the mesh after boot (MeshTime.h)
#define BOT_OPT_ALL           (BOT_OPT_SNR | BOT_OPT_YIELD | BOT_OPT_HEARD | BOT_OPT_NAMES | BOT_OPT_SPLIT | BOT_OPT_TIME)

// Second option byte (the record's former `reserved` byte). Bits are "off"
// switches so that a record written by older firmware (0) means the defaults.
#define BOT_OPT2_DIST_OFF     0x01 // no distance in replies
#define BOT_OPT2_TEST_FULL    0x02 // "test" also sends the hop list (default: summary only; "path" always does)
#define BOT_OPT2_SCREEN_OFF   0x04 // do not wake the display on a test
#define BOT_OPT2_KM           0x08 // distance in km (default miles)
#define BOT_OPT2_ALL          0x0F

#define BOT_SENDER_MAX        32   // sender name bytes kept for the mention (node names are up to 31)
#define BOT_SENDER_LOCS       24   // sender locations remembered (RAM only)
#define BOT_RECENT_TESTS      3    // tests shown on the display
#define BOT_LOG_SIZE          20   // answered tests kept for `bot log` (RAM only)
#define BOT_LOG_PATH_BYTES    24   // path bytes kept per logged test

// Airtime budget: at most this many replies in any 10 minutes (0 = no limit).
// A token bucket: full at boot, one reply's worth refills every 10 min / N.
#define BOT_BUDGET_WINDOW_MS  (10UL * 60 * 1000)
#define BOT_BUDGET_MAX        60
#define BOT_DEFAULT_BUDGET    20
#define BOT_MAXHOPS_MAX       64   // `bot maxhops`: 0 = answer from any distance
#define BOT_STATS_FILE        "/bot_stats"
#define BOT_STATS_SAVE_MS     (30UL * 60 * 1000)   // lifetime counter: at most one flash write per 30 min

// Split layout: the hop list follows the summary after this delay, so the
// two packets do not collide on air.
#ifndef BOT_SECOND_MSG_DELAY_MS
#define BOT_SECOND_MSG_DELAY_MS 2500
#endif
#define BOT_DEFAULT_OPTS      BOT_OPT_ALL

// "Heard via": copies of channel packets remembered for the reply.
#define BOT_HEARD_RING        24   // recent receptions on the bot channel
#define BOT_HEARD_MAX_LIST    6    // distinct last hops listed in one reply

// A group-text reply is "<ts(4)><txt_type(1)><text>"; BOT_TEXT_MAX matches
// MAX_TEXT_LEN so the 5-byte header plus NUL still fit one packet.
#define BOT_TEXT_MAX          160
#define BOT_REPLY_BUF         (BOT_TEXT_MAX + 6)

// Persisted record: magic + version + enabled + name + PSK length + PSK, then
// (v2) option bits + cooldown, then a trailing CRC-16 over the payload. A
// hashtag channel's name is kept (v5) so tools can show which channel is set;
// it is public by design, since the key is derived from it. A private
// channel has no name here, only its key.
struct BotCfgRecordV1 {
  char     magic[4];                //  0  "BOTC"
  uint8_t  version;                 //  4  1
  uint8_t  enabled;                 //  5
  char     name[BOT_NAME_MAX + 1];  //  6  17 B
  uint8_t  psk_len;                 // 23  0 (no channel), 16 or 32
  uint8_t  psk[32];                 // 24  zero-padded
};                                   // = 56 B
#define BOT_CFG_V1_PAYLOAD_BYTES 56
#define BOT_CFG_V1_RECORD_BYTES  58
static_assert(sizeof(BotCfgRecordV1) == BOT_CFG_V1_PAYLOAD_BYTES,
              "the v1 bot config record is frozen at 56 bytes");

struct BotCfgRecordV2 {
  char     magic[4];                //  0  "BOTC"
  uint8_t  version;                 //  4  2
  uint8_t  enabled;                 //  5
  char     name[BOT_NAME_MAX + 1];  //  6  17 B
  uint8_t  psk_len;                 // 23  0 (no channel), 16 or 32
  uint8_t  psk[32];                 // 24  zero-padded
  uint8_t  opts;                    // 56  BOT_OPT_* bits
  uint8_t  reserved;                // 57  0
  uint16_t cooldown_s;              // 58  0..BOT_COOLDOWN_MAX_S
};                                   // = 60 B
#define BOT_CFG_V2_PAYLOAD_BYTES 60
#define BOT_CFG_V2_RECORD_BYTES  62
static_assert(sizeof(BotCfgRecordV2) == BOT_CFG_V2_PAYLOAD_BYTES,
              "the v2 bot config record is frozen at 60 bytes");

struct BotCfgRecordV3 {
  char     magic[4];                //  0  "BOTC"
  uint8_t  version;                 //  4  3
  uint8_t  enabled;                 //  5
  char     name[BOT_NAME_MAX + 1];  //  6  17 B
  uint8_t  psk_len;                 // 23  0 (no channel), 16 or 32
  uint8_t  psk[32];                 // 24  zero-padded
  uint8_t  opts;                    // 56  BOT_OPT_* bits
  uint8_t  opts2;                   // 57  BOT_OPT2_* bits (0 in older records)
  uint16_t cooldown_s;              // 58  0..BOT_COOLDOWN_MAX_S
  char     trigger[BOT_TRIGGER_MAX + 1]; // 60  lowercase, "" = none
};                                   // = 76 B
#define BOT_CFG_V3_PAYLOAD_BYTES 76
#define BOT_CFG_V3_RECORD_BYTES  78
static_assert(sizeof(BotCfgRecordV3) == BOT_CFG_V3_PAYLOAD_BYTES,
              "the v3 bot config record is frozen at 76 bytes");

struct BotCfgRecordV4 {
  char     magic[4];                //  0  "BOTC"
  uint8_t  version;                 //  4  4
  uint8_t  enabled;                 //  5
  char     name[BOT_NAME_MAX + 1];  //  6  17 B
  uint8_t  psk_len;                 // 23  0 (no channel), 16 or 32
  uint8_t  psk[32];                 // 24  zero-padded
  uint8_t  opts;                    // 56  BOT_OPT_* bits
  uint8_t  opts2;                   // 57  BOT_OPT2_* bits (0 in older records)
  uint16_t cooldown_s;              // 58  0..BOT_COOLDOWN_MAX_S
  char     trigger[BOT_TRIGGER_MAX + 1]; // 60  lowercase, "" = none
  uint8_t  budget;                  // 76  replies per 10 min, 0 = no limit
  uint8_t  max_hops;                // 77  0 = any distance
  uint8_t  reserved[2];             // 78  0
};                                   // = 80 B
#define BOT_CFG_V4_PAYLOAD_BYTES 80
#define BOT_CFG_V4_RECORD_BYTES  82
static_assert(sizeof(BotCfgRecordV4) == BOT_CFG_V4_PAYLOAD_BYTES,
              "the v4 bot config record is frozen at 80 bytes");

struct BotCfgRecord {
  char     magic[4];                //  0  "BOTC"
  uint8_t  version;                 //  4  5
  uint8_t  enabled;                 //  5
  char     name[BOT_NAME_MAX + 1];  //  6  17 B
  uint8_t  psk_len;                 // 23  0 (no channel), 16 or 32
  uint8_t  psk[32];                 // 24  zero-padded
  uint8_t  opts;                    // 56  BOT_OPT_* bits
  uint8_t  opts2;                   // 57  BOT_OPT2_* bits (0 in older records)
  uint16_t cooldown_s;              // 58  0..BOT_COOLDOWN_MAX_S
  char     trigger[BOT_TRIGGER_MAX + 1]; // 60  lowercase, "" = none
  uint8_t  budget;                  // 76  replies per 10 min, 0 = no limit
  uint8_t  max_hops;                // 77  0 = any distance
  uint8_t  reserved[2];             // 78  0
  char     chan_name[BOT_CHAN_NAME_MAX + 1]; // 80  "#name" of a hashtag channel, "" otherwise
};                                   // = 96 B
#define BOT_CFG_PAYLOAD_BYTES 96
#define BOT_CFG_RECORD_BYTES  98   // payload + 2 B CRC-16
static_assert(sizeof(BotCfgRecord) == BOT_CFG_PAYLOAD_BYTES,
              "the bot config record is frozen at 96 bytes");

#endif // _CHAT_BOT_CONFIG_H

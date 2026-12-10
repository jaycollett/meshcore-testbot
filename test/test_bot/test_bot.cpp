// Native tests for the chat bot (ChatBot). Reach the feature through the same
// entry points MyMesh uses: onGroupData(), appendChannelByHash(), botCLI(), and
// load()/loop() for persistence.

#include <gtest/gtest.h>

#include <Arduino.h>        // g_mock_millis (NativeShim.h is force-included)
#include <initializer_list>
#include <string.h>
#include <string>
#include <vector>
#include <algorithm>

#include "ChatBot.h"
#include "MeshTime.h"
#include "CliUtil.h"
#include "KeyedChannel.h"
#include <helpers/TxtDataHelpers.h>   // TXT_TYPE_PLAIN
#include "../bot_support/CliReplyHelper.h"

static const char* HEX16 = "0123456789ABCDEF0123456789ABCDEF";

static std::string expectedChanHash() {
  uint8_t secret[16], hash;
  deriveChannelKey("#bottest", secret, &hash);
  char buf[8];
  snprintf(buf, sizeof(buf), "%02X", hash);
  return std::string(buf);
}

struct BotTest : public ::testing::Test {
  NativeFS fs;
  ChatBot bot;

  int sends = 0;
  std::string sent_text;
  std::vector<std::pair<std::string, uint32_t>> all_sent;   // text, delay
  std::vector<uint8_t> sent_secret;
  uint8_t sent_hash = 0, sent_profile = 0;
  uint32_t sent_delay = 0;
  uint32_t jitter_ms = 1500;
  bool fail_send = false;

  uint32_t sent_ts_hint = 0;
  uint8_t sent_hash_size = 0;

  static bool sendFn(void* ctx, const uint8_t* secret, uint8_t hash, uint8_t profile,
                     uint32_t delay, const char* text, size_t len,
                     uint32_t ts_hint, uint8_t path_hash_size) {
    BotTest* self = (BotTest*)ctx;
    self->sends++;
    if (self->fail_send) return false;
    self->sent_secret.assign(secret, secret + 32);
    self->sent_hash = hash;
    self->sent_profile = profile;
    self->sent_delay = delay;
    self->sent_text.assign(text, len);
    self->sent_ts_hint = ts_hint;
    self->sent_hash_size = path_hash_size;
    self->all_sent.push_back({ self->sent_text, delay });
    return true;
  }

  static uint32_t jitterFn(void* ctx) { return ((BotTest*)ctx)->jitter_ms; }

  void SetUp() override {
    g_mock_millis = 1000;
    bot.begin(&fs, this, sendFn, jitterFn);
  }
  void TearDown() override { g_mock_millis = 0; }

  // The original suite pins the stock behaviour: no SNR suffix and no
  // per-sender cooldown. The fork options have their own tests below.
  void arm(const char* hex = HEX16) {
    ASSERT_TRUE(bot.setChannel(hex));
    bot.setEnabled(true);
    bot.setOption(BOT_OPT_SNR, false);
    bot.setOption(BOT_OPT_HEARD, false);
    bot.setOption(BOT_OPT_NAMES, false);
    bot.setOption(BOT_OPT_SPLIT, false);
    bot.setOption2(BOT_OPT2_DIST_OFF, true);
    bot.setBudget(0);
    bot.setOption2(BOT_OPT2_TEST_FULL, true);   // the older tests use "test" for the full reply
    bot.setCooldown(0);
  }

  // Replies wait for their jitter delay inside the bot. Deliver a pending one
  // now without moving the test clock, so the rate-gate arithmetic of the
  // original tests is unchanged.
  void deliver() {
    if (!bot.hasPending()) return;
    uint32_t t = g_mock_millis;
    g_mock_millis = bot.pendingDueMs();
    bot.tick();
    g_mock_millis = t;
  }

  void expectSilentAfter(int already, std::initializer_list<const char*> msgs) {
    for (const char* q : msgs) {
      feed("Alice", q);
      EXPECT_EQ(sends, already) << q;
    }
  }

  void expectSilent(std::initializer_list<const char*> msgs) {
    for (const char* q : msgs) {
      feed("Alice", q);
      EXPECT_EQ(sends, 0) << q;
    }
  }

  // Feed one decrypted group text. `path` is raw path bytes; hash_size groups
  // them into hops the way the sender's Path Hash Size setting does.
  void feed(const char* sender, const char* text, uint8_t hash_size = 2,
            const std::vector<uint8_t>& path = {}, uint8_t profile = 0) {
    feedRaw(sender, text, hash_size, path, profile);
    deliver();
  }

  int8_t snr_q = 0;   // SNR * 4 stamped on the next fed packet

  void feedRaw(const char* sender, const char* text, uint8_t hash_size = 2,
               const std::vector<uint8_t>& path = {}, uint8_t profile = 0) {
    uint8_t data[256];
    memset(data, 0, sizeof(data));
    uint32_t ts = 12345;
    memcpy(data, &ts, 4);
    data[4] = TXT_TYPE_PLAIN;
    std::string body = std::string(sender) + ": " + text;
    memcpy(data + 5, body.c_str(), body.size() + 1);

    mesh::Packet pkt;
    pkt.setPathHashSizeAndCount(hash_size, (uint8_t)(path.size() / hash_size));
    if (!path.empty()) memcpy(pkt.path, path.data(), path.size());
    (void)profile;   // stock MeshCore: single radio profile
    pkt._snr = snr_q;

    // On-air identity for "heard via": same sender+text = same packet.
    pkt.header = (uint8_t)(PAYLOAD_TYPE_GRP_TXT << PH_TYPE_SHIFT);
    pkt.payload[0] = bot.getChanHash();
    pkt.payload_len = (uint16_t)(1 + std::min<size_t>(body.size(), 60));
    memcpy(pkt.payload + 1, body.c_str(), pkt.payload_len - 1);
    bot.onRawRx(&pkt);

    mesh::GroupChannel chan;
    memset(&chan, 0, sizeof(chan));
    chan.hash[0] = bot.getChanHash();
    memcpy(chan.secret, bot.getPsk(), sizeof(chan.secret));
    bot.onGroupData(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, data, 5 + body.size(), NULL, "NodeName");
  }

  void flushSave() {
    g_mock_millis += LAZY_SAVE_DELAY_MS + 1;
    bot.loop(&fs);
  }

  // Run a CLI command through a canaried buffer and return the reply.
  std::string cli(const char* cmd) {
    const char* sub = cmd + 3;   // MyMesh strips the "bot" verb before dispatch
    while (*sub == ' ') sub++;
    CliReplyBuf buf;
    botCLI(bot, sub, buf.reply());
    buf.check(cmd);
    return buf.reply();
  }
};

// ---------------------------------------------------------------- defaults

TEST_F(BotTest, FreshNodeIsOffWithNoChannelAndWritesNoFile) {
  EXPECT_FALSE(bot.isEnabled());
  EXPECT_EQ(bot.getPskLen(), 0);
  EXPECT_EQ(bot.getChanHash(), 0);
  EXPECT_EQ(bot.getName()[0], 0);
  flushSave();
  EXPECT_TRUE(fs.files.empty());
}

TEST_F(BotTest, DisabledBotIgnoresEverything) {
  arm();
  bot.setEnabled(false);
  feed("Alice", "test");
  EXPECT_EQ(sends, 0);
  EXPECT_EQ(bot.isEnabled(), false);
}

TEST_F(BotTest, WrongChannelOrTypeIsIgnored) {
  arm();
  uint8_t data[64];
  memset(data, 0, sizeof(data));
  data[4] = TXT_TYPE_PLAIN;
  mesh::Packet pkt;
  mesh::GroupChannel chan;
  memset(&chan, 0, sizeof(chan));
  chan.hash[0] = bot.getChanHash();
  chan.secret[0] ^= 1;   // hash matches but secret does not
  bot.onGroupData(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, data, 6, NULL, "NodeName");
  EXPECT_EQ(sends, 0);
  feed("Alice", "test");
  EXPECT_EQ(sends, 1);
}

// Core decides a 16-byte key by checking that bytes 16..31 are zero, and HMACs
// all 32 bytes (BaseChatMesh.cpp / Utils.cpp). A garbage tail makes the channel
// match its hash but fail to decrypt. Poison the stack first so an uninitialised
// tail cannot pass by luck on a fresh stack page.
static void poisonStack() {
  volatile uint8_t junk[128];
  memset((void*)junk, 0xA5, sizeof(junk));
}

TEST_F(BotTest, ChannelSpecZeroPadsSixteenByteKeys) {
  uint8_t secret[PUB_KEY_SIZE], len, hash;
  memset(secret, 0xA5, sizeof(secret));
  ASSERT_TRUE(parseChannelSpec("#bottest", secret, &len, &hash));
  EXPECT_EQ(len, 16);
  for (int i = 16; i < PUB_KEY_SIZE; i++) EXPECT_EQ(secret[i], 0) << i;

  memset(secret, 0xA5, sizeof(secret));
  ASSERT_TRUE(parseChannelSpec(HEX16, secret, &len, &hash));
  EXPECT_EQ(len, 16);
  for (int i = 16; i < PUB_KEY_SIZE; i++) EXPECT_EQ(secret[i], 0) << i;
}

TEST_F(BotTest, KeyOfferedToCoreIsZeroPadded) {
  poisonStack();
  ASSERT_TRUE(bot.setChannel("#bottest"));
  bot.setEnabled(true);
  uint8_t h[1] = { bot.getChanHash() };
  mesh::GroupChannel dest[2];
  memset(dest, 0xFF, sizeof(dest));   // core's candidate array is raw stack
  ASSERT_EQ(bot.appendChannelByHash(h, dest, 2, 0), 1);
  for (int i = 16; i < PUB_KEY_SIZE; i++) EXPECT_EQ(dest[0].secret[i], 0) << i;
  for (int i = 16; i < PUB_KEY_SIZE; i++) EXPECT_EQ(bot.getPsk()[i], 0) << i;
}

// ---------------------------------------------------------------- channels

TEST_F(BotTest, HashtagChannelMatchesFilterDerivation) {
  uint8_t secret[16], hash;
  deriveChannelKey("#bottest", secret, &hash);
  ASSERT_TRUE(bot.setChannel("#bottest"));
  EXPECT_EQ(bot.getPskLen(), 16);
  EXPECT_EQ(bot.getChanHash(), hash);
  EXPECT_EQ(memcmp(bot.getPsk(), secret, 16), 0);
}

TEST_F(BotTest, HexAndHashtagFormsAndOff) {
  EXPECT_FALSE(bot.setChannel("#"));
  EXPECT_FALSE(bot.setChannel("zz"));
  EXPECT_FALSE(bot.setChannel("0123456789ABCDEF"));
  EXPECT_TRUE(bot.setChannel(HEX16));
  EXPECT_EQ(bot.getPskLen(), 16);
  EXPECT_TRUE(bot.setChannel("#bottest"));
  EXPECT_EQ(bot.getPskLen(), 16);
  bot.clearChannel();
  EXPECT_EQ(bot.getPskLen(), 0);
  EXPECT_EQ(bot.getChanHash(), 0);
}

TEST_F(BotTest, AppendChannelByHashOffersOnlyWhenEnabledAndSet) {
  uint8_t hash[1] = { (uint8_t)bot.getChanHash() };
  mesh::GroupChannel dest[4];
  memset(dest, 0, sizeof(dest));
  EXPECT_EQ(bot.appendChannelByHash(hash, dest, 4, 0), 0);   // no key yet
  bot.setEnabled(true);
  EXPECT_EQ(bot.appendChannelByHash(hash, dest, 4, 0), 0);   // still no key
  ASSERT_TRUE(bot.setChannel(HEX16));
  hash[0] = bot.getChanHash();
  EXPECT_EQ(bot.appendChannelByHash(hash, dest, 4, 0), 1);
  EXPECT_EQ(dest[0].hash[0], hash[0]);
  EXPECT_EQ(memcmp(dest[0].secret, bot.getPsk(), 32), 0);
  // duplicate key already offered: no second slot burned
  EXPECT_EQ(bot.appendChannelByHash(hash, dest, 4, 1), 0);
  hash[0] ^= 1;
  EXPECT_EQ(bot.appendChannelByHash(hash, dest, 4, 1), 0);
  EXPECT_EQ(bot.appendChannelByHash(hash, dest, 1, 1), 0);   // list full
}

// ---------------------------------------------------------------- matching

TEST_F(BotTest, UnifiedAliasesAllReachThePathReply) {
  arm();
  const char* triggers[] = { "test", "t", "path", "p", "m", "mt", "TEST",
                             "  test  ", "\ttest\r\n", " T " };
  const std::vector<uint8_t> path = { 0x1A, 0x2B, 0x3C, 0x4D };
  for (const char* tr : triggers) {
    sends = 0;
    feed("Alice", tr, 2, path);
    ASSERT_EQ(sends, 1) << tr;
    EXPECT_EQ(sent_text, std::string("NodeName: @[Alice] 2h\n1A2B 3C4D")) << tr;
    g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  }
}

TEST_F(BotTest, SubstringVariantsAreSilent) {
  arm();
  expectSilent({ "multitest", "mtest", "atest", "testing 123", "multipath" });
}

TEST_F(BotTest, TruncatedTextCannotLookLikeACommand) {
  arm();
  std::string padded = "test";
  padded.append(30, ' ');
  padded += "X";
  feed("Alice", padded.c_str());
  EXPECT_EQ(sends, 0);
}

TEST_F(BotTest, LongSenderNameStillAllowsExactCommand) {
  arm();
  feed("AVeryLongSenderNameThatExceedsTheSenderBuffer", "test");
  EXPECT_EQ(sends, 1);
}

TEST_F(BotTest, IgnoresOtherBotTrafficMentioningW0RMT) {
  arm();
  expectSilent({
    "ack @[🔥 W0RMT 02] | cf18,55f6,0700 (3 hops) | Received at: 16:08:02",
    "ack @[🔥 W0RMT 02] | cf18,d947,df7c (3 hops) | SNR: -1.5 dB | "
    "RSSI: -95 dBm | Received at: 16:08:02",
    "[97ce] @[🔥 W0RMT 02] | 6 hops, 2-byte hashes, SNR 12.50 | recv 17:08:00",
    "@[🔥 W0RMT 02] 2h",
    "@[W0RMT 02]\nCF18 D947 DF7C 114D F877 9556"
  });
}

TEST_F(BotTest, PingIsMentionOnlyAndPNeverMeansPing) {
  arm();
  feed("Alice", "ping");
  ASSERT_EQ(sends, 1);
  EXPECT_EQ(sent_text, "NodeName: @[Alice]");
  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  feed("Alice", "p");
  ASSERT_EQ(sends, 2);
  EXPECT_EQ(sent_text, "NodeName: @[Alice] 0h\ndirect");
  feed("Alice", "ping, test");   // the parsed text of a help reply
  EXPECT_EQ(sends, 2);
}

TEST_F(BotTest, HelpHasNoMentionLine) {
  arm();
  feed("Alice", "help");
  ASSERT_EQ(sends, 1);
  EXPECT_EQ(sent_text, "Commands: ping, test, path");
  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  feed("Alice", "h");
  EXPECT_EQ(sent_text, "Commands: ping, test, path");
  feed("Alice", "help me");
  EXPECT_EQ(sends, 2);
}

TEST_F(BotTest, UnrelatedAndSingleLettersInsideWordsAreSilent) {
  arm();
  expectSilent({ "hello", "hi", "I saw a t earlier", "status time", "weather",
                 "!t", "Commands", "W0RMT", "3h", "@[Alice]", "t!", "test." });
}

TEST_F(BotTest, MixedMessagesAreSilent) {
  arm();
  expectSilent({ "ping test", "test path", "mt test" });
}

TEST_F(BotTest, HopCountSuffixUsesReceivedPathGroups) {
  arm();
  feed("Alice", "test", 2, { 0x1A, 0x2B, 0x3C, 0x4D, 0x5E, 0x6F });
  EXPECT_EQ(sent_text, "NodeName: @[Alice] 3h\n1A2B 3C4D 5E6F");
  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  feed("Alice", "test", 2, { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10 });
  EXPECT_EQ(sent_text, "NodeName: @[Alice] 5h\n0102 0304 0506 0708 090A");
  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  feed("Alice", "test");
  EXPECT_EQ(sent_text, "NodeName: @[Alice] 0h\ndirect");
}

TEST_F(BotTest, LongPathShowsFullHopsAndMarkedCut) {
  arm();
  feed("Alice", "test", 2, std::vector<uint8_t>(62, 0xAB));   // 31 two-byte hashes
  ASSERT_EQ(sends, 1);
  EXPECT_LE(sent_text.size(), (size_t)BOT_TEXT_MAX);
  size_t nl = sent_text.find('\n');
  ASSERT_NE(nl, std::string::npos);
  EXPECT_EQ(sent_text.substr(0, nl), "NodeName: @[Alice] 31h");
  std::string shown = sent_text.substr(nl + 1);
  ASSERT_GE(shown.size(), 3u);
  EXPECT_EQ(shown.substr(shown.size() - 3), "...");
  EXPECT_LT(shown.size(), 31u * 5);
}

TEST_F(BotTest, BotNamePrefixAndSenderSanitation) {
  arm();
  bot.setName("TestBot");
  feed("  A\x01lice  ", "test");
  ASSERT_EQ(sends, 1);
  EXPECT_EQ(sent_text, "TestBot: @[Alice] 0h\ndirect");
  bot.setName("");
  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  feed("", "test", 2, {});
  EXPECT_EQ(sent_text, "NodeName: @[anon] 0h\ndirect");
}

TEST_F(BotTest, PathRenderingForEachHashSize) {
  arm();
  const uint8_t p1[] = { 0x1A, 0x2B, 0x3C };
  feed("Alice", "test", 1, std::vector<uint8_t>(p1, p1 + 3));
  EXPECT_EQ(sent_text, "NodeName: @[Alice] 3h\n1A 2B 3C");
  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  const uint8_t p3[] = { 1, 2, 3, 4, 5, 6 };
  feed("Alice", "test", 3, std::vector<uint8_t>(p3, p3 + 6));
  EXPECT_EQ(sent_text, "NodeName: @[Alice] 2h\n010203 040506");
}

TEST_F(BotTest, SendMetadataAndReplyBound) {
  arm();
  const uint8_t p[] = { 0xAA, 0xBB, 0xCC, 0xDD };
  feed("Alice", "test", 2, std::vector<uint8_t>(p, p + 4), 1);
  EXPECT_EQ(sends, 1);
  EXPECT_EQ(sent_hash, bot.getChanHash());
  EXPECT_EQ(sent_profile, 0);
  EXPECT_EQ(sent_delay, 0u);   // the bot itself held the reply for its jitter
  EXPECT_EQ(sent_secret, std::vector<uint8_t>(bot.getPsk(), bot.getPsk() + 32));
  EXPECT_LE(sent_text.size(), (size_t)BOT_TEXT_MAX);
}

// ---------------------------------------------------------------- rate gate

TEST_F(BotTest, GlobalIntervalSuppressesSecondReply) {
  arm();
  feed("Alice", "test");
  feed("Bob", "ping");
  EXPECT_EQ(sends, 1);
  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  feed("Bob", "ping");
  EXPECT_EQ(sends, 2);
}

TEST_F(BotTest, FailedSendLeavesNoRateState) {
  arm();
  fail_send = true;
  feed("Alice", "test");
  EXPECT_EQ(sends, 1);
  fail_send = false;
  feed("Alice", "test");   // same millis: the failed send closed no interval
  EXPECT_EQ(sends, 2);
}

// ---------------------------------------------------------------- persistence

TEST_F(BotTest, ConfigRoundTripsThroughBotCfg) {
  arm();
  bot.setName("TestBot");
  flushSave();
  ASSERT_TRUE(fs.exists(BOT_CFG_FILE));
  ChatBot loaded;
  loaded.load(&fs);
  EXPECT_TRUE(loaded.isEnabled());
  EXPECT_STREQ(loaded.getName(), "TestBot");
  EXPECT_EQ(loaded.getPskLen(), 16);
  EXPECT_EQ(loaded.getChanHash(), bot.getChanHash());
  EXPECT_EQ(memcmp(loaded.getPsk(), bot.getPsk(), 32), 0);
}

TEST_F(BotTest, CorruptRecordsFallBackToDefaults) {
  bot.setEnabled(true);
  ASSERT_TRUE(bot.setChannel(HEX16));
  flushSave();
  std::vector<uint8_t> good = fs.files[BOT_CFG_FILE];
  ASSERT_EQ(good.size(), BOT_CFG_RECORD_BYTES);

  // bad magic
  fs.files[BOT_CFG_FILE] = good;
  fs.files[BOT_CFG_FILE][0] ^= 1;
  bot.load(&fs);
  EXPECT_FALSE(bot.isEnabled());
  // bad version
  fs.files[BOT_CFG_FILE] = good;
  fs.files[BOT_CFG_FILE][4] = 9;
  bot.load(&fs);
  EXPECT_FALSE(bot.isEnabled());
  // bad CRC
  fs.files[BOT_CFG_FILE] = good;
  fs.files[BOT_CFG_FILE][BOT_CFG_PAYLOAD_BYTES] ^= 1;
  bot.load(&fs);
  EXPECT_FALSE(bot.isEnabled());
  // short / long
  fs.files[BOT_CFG_FILE] = std::vector<uint8_t>(good.begin(), good.end() - 1);
  bot.load(&fs);
  EXPECT_FALSE(bot.isEnabled());
  fs.files[BOT_CFG_FILE] = good;
  fs.files[BOT_CFG_FILE].push_back(0);
  bot.load(&fs);
  EXPECT_FALSE(bot.isEnabled());
  // bad psk_len
  fs.files[BOT_CFG_FILE] = good;
  fs.files[BOT_CFG_FILE][23] = 7;
  bot.load(&fs);
  EXPECT_FALSE(bot.isEnabled());
}

// ---------------------------------------------------------------- CLI

TEST_F(BotTest, CliStatusOnOffNameAndChan) {
  EXPECT_EQ(cli("bot"), "bot: off, name (node), chan (none), trigger (none), layout split, snr on, heard on, names on, yield on, time on, cooldown 30s");
  EXPECT_EQ(cli("bot on"), "OK - bot on");
  EXPECT_EQ(cli("bot name TestBot"), "OK - name set");
  EXPECT_EQ(cli("bot chan #bottest"), "OK - chan h=" + expectedChanHash());
  EXPECT_EQ(cli("bot"), "bot: on, name TestBot, chan h=" + expectedChanHash() +
                        ", trigger (none), layout split, snr on, heard on, names on, yield on, time on, cooldown 30s");
  EXPECT_EQ(cli("bot name"), "OK - name set");
  EXPECT_EQ(cli("bot chan off"), "OK - chan cleared");
  EXPECT_EQ(cli("bot off"), "OK - bot off");
}

TEST_F(BotTest, CliAcceptsAFullLength32BytePsk) {
  const char* hex64 = "000102030405060708090A0B0C0D0E0F"
                      "101112131415161718191A1B1C1D1E1F";
  std::string cmd = std::string("bot chan ") + hex64;
  uint8_t key[32], h;
  int key_len = 0;
  ASSERT_TRUE(cliDecodePskHex(hex64, key, sizeof(key), &key_len));
  mesh::Utils::sha256(&h, 1, key, 32);
  char expected[24];
  snprintf(expected, sizeof(expected), "OK - chan h=%02X", h);
  EXPECT_EQ(cli(cmd.c_str()), expected);
  EXPECT_EQ(bot.getPskLen(), 32);
}

TEST_F(BotTest, CliRejectsBothChanFormsAndBadValues) {
  std::string both = std::string("bot chan #bottest ") + HEX16;
  EXPECT_EQ(cli(both.c_str()), "Err - usage: chan #<name>|<psk-hex> | chan off");
  EXPECT_EQ(cli("bot chan #"), "Err - chan name must be 1..15 chars");
  EXPECT_EQ(cli("bot chan 0123"), "Err - psk must be 32 or 64 hex digits");
  EXPECT_EQ(cli("bot name thisnameiswaytoolongtofit"), "Err - name must be 1..16 chars");
  EXPECT_EQ(cli("bot hops 2"), "Err - usage: on|off|name|chan|trigger|test|layout|snr|heard|names|yield|time|dist|screen|units|cooldown|budget|maxhops|opts|log|stats");
  EXPECT_EQ(cli("bot nonsense"), "Err - usage: on|off|name|chan|trigger|test|layout|snr|heard|names|yield|time|dist|screen|units|cooldown|budget|maxhops|opts|log|stats");
  EXPECT_EQ(cli("bot tips reset"), "Err - usage: on|off|name|chan|trigger|test|layout|snr|heard|names|yield|time|dist|screen|units|cooldown|budget|maxhops|opts|log|stats");
  EXPECT_EQ(cli("bot on junk"), "Err - usage: bot on|off");
}

TEST_F(BotTest, NonPlainTextWrongTypeAndShortPayloadAreIgnored) {
  arm();
  uint8_t data[64];
  mesh::Packet pkt;
  mesh::GroupChannel chan;
  memset(&chan, 0, sizeof(chan));
  chan.hash[0] = bot.getChanHash();
  memcpy(chan.secret, bot.getPsk(), sizeof(chan.secret));

  // too short for the 5-byte group-text header
  bot.onGroupData(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, data, 4, NULL, "NodeName");
  EXPECT_EQ(sends, 0);

  memset(data, 0, sizeof(data));
  data[4] = TXT_TYPE_CLI_DATA << 2;
  memcpy(data + 5, "Alice: test", 12);
  bot.onGroupData(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, data, 17, NULL, "NodeName");
  EXPECT_EQ(sends, 0);

  data[4] = TXT_TYPE_PLAIN;
  bot.onGroupData(&pkt, PAYLOAD_TYPE_GRP_DATA, chan, data, 17, NULL, "NodeName");
  EXPECT_EQ(sends, 0);
}

TEST_F(BotTest, LongPskWorksAndOffKeepsTheChannel) {
  const char* hex64 = "000102030405060708090A0B0C0D0E0F"
                      "101112131415161718191A1B1C1D1E1F";
  ASSERT_TRUE(bot.setChannel(hex64));
  EXPECT_EQ(bot.getPskLen(), 32);
  bot.setEnabled(true);
  bot.setCooldown(0);   // this test re-sends as the same sender
  bot.setOption(BOT_OPT_SPLIT, false);
  bot.setOption(BOT_OPT_HEARD, false);
  feed("Alice", "test");
  ASSERT_EQ(sends, 1);
  uint8_t expected_hash;
  mesh::Utils::sha256(&expected_hash, 1, bot.getPsk(), 32);
  EXPECT_EQ(bot.getChanHash(), expected_hash);

  bot.setEnabled(false);
  EXPECT_EQ(bot.getPskLen(), 32);   // off preserves the key
  bot.setEnabled(true);             // one command to re-enable
  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  feed("Alice", "test");
  EXPECT_EQ(sends, 2);
}

TEST_F(BotTest, RecordBytesAreDeterministic) {
  arm();
  bot.setName("TestBot");
  flushSave();
  std::vector<uint8_t> first = fs.files[BOT_CFG_FILE];
  ASSERT_EQ(first.size(), BOT_CFG_RECORD_BYTES);
  fs.files.erase(BOT_CFG_FILE);
  bot.save(&fs);   // write the same state again
  EXPECT_EQ(fs.files[BOT_CFG_FILE], first);
}

TEST_F(BotTest, FirstReplyAtMillisZeroClosesTheGate) {
  g_mock_millis = 0;
  arm();
  feed("Alice", "test");
  ASSERT_EQ(sends, 1);
  feed("Alice", "test");   // millis still 0: must be suppressed
  EXPECT_EQ(sends, 1);
}

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

// ================================================================ fork options
// Last-hop SNR, yield-to-other-bots and per-sender cooldown.

TEST_F(BotTest, ReplyIsHeldForItsJitterThenSent) {
  arm();
  jitter_ms = 2000;
  feedRaw("Alice", "test");
  EXPECT_EQ(sends, 0);
  EXPECT_TRUE(bot.hasPending());
  g_mock_millis += 1999;
  bot.tick();
  EXPECT_EQ(sends, 0);
  g_mock_millis += 1;
  bot.tick();
  EXPECT_EQ(sends, 1);
  EXPECT_FALSE(bot.hasPending());
  bot.tick();
  EXPECT_EQ(sends, 1);
}

TEST_F(BotTest, SnrSuffixOnTestAndPingButNotHelp) {
  arm();
  bot.setOption(BOT_OPT_SNR, true);
  snr_q = 26;   // 6.5 dB
  feed("Alice", "test", 2, { 0x1A, 0x2B, 0x3C, 0x4D, 0x5E, 0x6F });
  EXPECT_EQ(sent_text, "NodeName: @[Alice] 3h snr 6.5\n1A2B 3C4D 5E6F");
  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  snr_q = 40;
  feed("Alice", "test");
  EXPECT_EQ(sent_text, "NodeName: @[Alice] 0h snr 10\ndirect");
  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  snr_q = -30;
  feed("Alice", "ping");
  EXPECT_EQ(sent_text, "NodeName: @[Alice] snr -7.5");
  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  feed("Alice", "help");
  EXPECT_EQ(sent_text, "Commands: ping, test, path");
}

TEST_F(BotTest, SnrQuarterStepsFormatExactly) {
  arm();
  bot.setOption(BOT_OPT_SNR, true);
  const struct { int8_t q; const char* s; } cases[] = {
    { 0, " snr 0" }, { 1, " snr 0.25" }, { 3, " snr 0.75" }, { -1, " snr -0.25" },
    { -2, " snr -0.5" }, { 127, " snr 31.75" }, { -128, " snr -32" },
  };
  for (const auto& c : cases) {
    snr_q = c.q;
    feed("Alice", "ping");
    EXPECT_EQ(sent_text, std::string("NodeName: @[Alice]") + c.s) << (int)c.q;
    g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  }
}

TEST_F(BotTest, YieldsWhenAnotherBotAnswersTheSameSenderFirst) {
  arm();
  feedRaw("Alice", "test");
  ASSERT_TRUE(bot.hasPending());
  feedRaw("OtherBot", "@[Alice] 2h\n1A2B 3C4D");   // someone else answered
  EXPECT_FALSE(bot.hasPending());
  g_mock_millis += 5000;
  bot.tick();
  EXPECT_EQ(sends, 0);
  EXPECT_EQ(bot.getYielded(), 1u);
}

TEST_F(BotTest, YieldIgnoresRepliesToOtherSendersAndCanBeTurnedOff) {
  arm();
  feedRaw("Alice", "test");
  feedRaw("OtherBot", "@[Bob] 1h\nAAAA");          // not our request
  EXPECT_TRUE(bot.hasPending());
  deliver();
  EXPECT_EQ(sends, 1);

  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  bot.setOption(BOT_OPT_YIELD, false);
  feedRaw("Alice", "test");
  feedRaw("OtherBot", "@[Alice] 2h\n1A2B 3C4D");
  EXPECT_TRUE(bot.hasPending());
  deliver();
  EXPECT_EQ(sends, 2);
}

TEST_F(BotTest, YieldMatchesLongSenderNamesByPrefix) {
  arm();
  feedRaw("AVeryLongNodeName-01", "test");   // 20 chars, longer than our name field
  feedRaw("OtherBot", "@[AVeryLongNodeName-01] 1h\nAAAA");
  EXPECT_FALSE(bot.hasPending());
}

TEST_F(BotTest, AnotherTriggerWhilePendingIsIgnored) {
  arm();
  feedRaw("Alice", "test");
  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;   // gate open, but one reply is in flight
  feedRaw("Bob", "test");
  deliver();
  EXPECT_EQ(sends, 1);
  EXPECT_NE(sent_text.find("@[Alice]"), std::string::npos);
}

TEST_F(BotTest, DisablingOrChangingChannelDropsThePendingReply) {
  arm();
  feedRaw("Alice", "test");
  bot.setEnabled(false);
  EXPECT_FALSE(bot.hasPending());
  bot.setEnabled(true);
  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  feedRaw("Alice", "test");
  ASSERT_TRUE(bot.setChannel("#bottest"));
  EXPECT_FALSE(bot.hasPending());
  g_mock_millis += 10000;
  bot.tick();
  EXPECT_EQ(sends, 0);
}

TEST_F(BotTest, FailedDeferredSendRestoresTheGate) {
  arm();
  fail_send = true;
  feed("Alice", "test");
  EXPECT_EQ(sends, 1);
  fail_send = false;
  feed("Alice", "test");   // same millis: the failed send closed no interval
  EXPECT_EQ(sends, 2);
}

TEST_F(BotTest, PerSenderCooldown) {
  arm();
  bot.setCooldown(30);
  feed("Alice", "test");
  EXPECT_EQ(sends, 1);
  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  feed("Alice", "test");            // inside Alice's 30 s window
  EXPECT_EQ(sends, 1);
  EXPECT_EQ(bot.getCooled(), 1u);
  feed("Bob", "test");              // a different sender is not affected
  EXPECT_EQ(sends, 2);
  g_mock_millis += 30000;
  feed("Alice", "test");
  EXPECT_EQ(sends, 3);
}

TEST_F(BotTest, CooldownRemembersSeveralSendersAndEvictsTheOldest) {
  arm();
  bot.setCooldown(3600);
  char nm[8];
  for (int i = 0; i < BOT_RECENT_SENDERS + 1; i++) {
    snprintf(nm, sizeof(nm), "N%d", i);
    feed(nm, "test");
    g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  }
  EXPECT_EQ(sends, BOT_RECENT_SENDERS + 1);
  feed("N0", "test");               // evicted: answered again
  EXPECT_EQ(sends, BOT_RECENT_SENDERS + 2);
  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  feed("N5", "test");               // still remembered
  EXPECT_EQ(sends, BOT_RECENT_SENDERS + 2);
}

TEST_F(BotTest, CliSnrYieldCooldown) {
  EXPECT_EQ(cli("bot snr off"), "OK - snr off");
  EXPECT_FALSE(bot.hasOption(BOT_OPT_SNR));
  EXPECT_EQ(cli("bot yield off"), "OK - yield off");
  EXPECT_FALSE(bot.hasOption(BOT_OPT_YIELD));
  EXPECT_EQ(cli("bot snr on"), "OK - snr on");
  EXPECT_EQ(cli("bot cooldown 0"), "OK - cooldown 0s");
  EXPECT_EQ(cli("bot cooldown 3600"), "OK - cooldown 3600s");
  EXPECT_EQ(bot.getCooldown(), 3600);
  EXPECT_EQ(cli("bot cooldown 3601"), "Err - usage: bot cooldown <0..3600 s>");
  EXPECT_EQ(cli("bot cooldown -1"), "Err - usage: bot cooldown <0..3600 s>");
  EXPECT_EQ(cli("bot cooldown"), "Err - usage: bot cooldown <0..3600 s>");
  EXPECT_EQ(cli("bot snr maybe"), "Err - usage: bot snr on|off");
  EXPECT_EQ(cli("bot yield"), "Err - usage: bot yield on|off");
  EXPECT_EQ(bot.getCooldown(), 3600);
}

TEST_F(BotTest, OptionsRoundTripThroughBotCfg) {
  arm();
  bot.setOption(BOT_OPT_YIELD, false);
  bot.setCooldown(120);
  flushSave();
  ASSERT_EQ(fs.files[BOT_CFG_FILE].size(), (size_t)BOT_CFG_RECORD_BYTES);
  ChatBot loaded;
  loaded.load(&fs);
  EXPECT_FALSE(loaded.hasOption(BOT_OPT_SNR));   // arm() turned it off
  EXPECT_FALSE(loaded.hasOption(BOT_OPT_YIELD));
  EXPECT_EQ(loaded.getCooldown(), 120);
}

TEST_F(BotTest, StockV1RecordLoadsWithDefaultsAndIsUpgraded) {
  BotCfgRecordV1 v1;
  memset(&v1, 0, sizeof(v1));
  memcpy(v1.magic, BOT_CFG_MAGIC, 4);
  v1.version = 1;
  v1.enabled = 1;
  strcpy(v1.name, "OldBot");
  v1.psk_len = 16;
  uint8_t key[32]; uint8_t len, hash;
  ASSERT_TRUE(parseChannelSpec(HEX16, key, &len, &hash));
  memcpy(v1.psk, key, 32);
  uint16_t crc = crc16_ccitt((const uint8_t*)&v1, sizeof(v1));
  std::vector<uint8_t> file((const uint8_t*)&v1, (const uint8_t*)&v1 + sizeof(v1));
  file.push_back((uint8_t)(crc & 0xFF));
  file.push_back((uint8_t)(crc >> 8));
  ASSERT_EQ(file.size(), (size_t)BOT_CFG_V1_RECORD_BYTES);
  fs.files[BOT_CFG_FILE] = file;

  ChatBot loaded;
  loaded.load(&fs);
  EXPECT_TRUE(loaded.isEnabled());
  EXPECT_STREQ(loaded.getName(), "OldBot");
  EXPECT_EQ(loaded.getChanHash(), hash);
  EXPECT_EQ(loaded.getOptions(), BOT_DEFAULT_OPTS);
  EXPECT_EQ(loaded.getCooldown(), BOT_DEFAULT_COOLDOWN_S);
  g_mock_millis += LAZY_SAVE_DELAY_MS + 1;
  loaded.loop(&fs);                 // the v1 file is rewritten as v2
  EXPECT_EQ(fs.files[BOT_CFG_FILE].size(), (size_t)BOT_CFG_RECORD_BYTES);
}

TEST_F(BotTest, V2RecordWithOutOfRangeCooldownIsRejected) {
  arm();
  flushSave();
  std::vector<uint8_t> good = fs.files[BOT_CFG_FILE];
  BotCfgRecord rec;
  memcpy(&rec, good.data(), sizeof(rec));
  rec.cooldown_s = BOT_COOLDOWN_MAX_S + 1;
  uint16_t crc = crc16_ccitt((const uint8_t*)&rec, sizeof(rec));
  memcpy(good.data(), &rec, sizeof(rec));
  memcpy(good.data() + sizeof(rec), &crc, 2);
  fs.files[BOT_CFG_FILE] = good;
  ChatBot loaded;
  loaded.load(&fs);
  EXPECT_FALSE(loaded.isEnabled());
}

TEST_F(BotTest, OwnStyleRepliesAndChatterNeverTrigger) {
  arm();
  bot.setOption(BOT_OPT_SNR, true);
  expectSilent({ "NodeName: @[Alice] 0h snr 10", "@[Alice] 3h", "snr", "testing", "multitest",
                 "Commands: ping, test, path" });
}

TEST_F(BotTest, CustomTriggerAnswersLikeTestAndIsCaseInsensitive) {
  arm();
  ASSERT_TRUE(bot.setTrigger("Radiocheck"));
  EXPECT_STREQ(bot.getTrigger(), "radiocheck");
  feed("Alice", "RADIOCHECK", 2, { 0x1A, 0x2B });
  ASSERT_EQ(sends, 1);
  EXPECT_EQ(sent_text, "NodeName: @[Alice] 1h\n1A2B");
  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  feed("Alice", "test");               // built-ins still work
  EXPECT_EQ(sends, 2);
  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  expectSilentAfter(2, { "radiocheck please", "radio", "xradiocheck" });
  feed("Alice", "help");
  EXPECT_EQ(sent_text, "Commands: ping, test, path, radiocheck");
}

TEST_F(BotTest, TriggerValidationAndCli) {
  EXPECT_FALSE(bot.setTrigger("two words"));
  EXPECT_FALSE(bot.setTrigger("waytoolongtriggerword"));
  EXPECT_FALSE(bot.setTrigger("bad,comma"));
  EXPECT_EQ(cli("bot trigger rc!"), "OK - trigger rc!");
  EXPECT_EQ(cli("bot trigger"), "OK - trigger cleared");
  EXPECT_EQ(bot.getTrigger()[0], 0);
  EXPECT_EQ(cli("bot trigger Ping-Me"), "OK - trigger ping-me");
  EXPECT_EQ(cli("bot trigger a b"), "Err - usage: bot trigger [<word>] (1..15 chars, no spaces)");
  EXPECT_EQ(cli("bot trigger off"), "OK - trigger cleared");
}

TEST_F(BotTest, TriggerRoundTripsAndLongestStatusFits) {
  bot.setEnabled(true);
  bot.setName("ABCDEFGHIJKLMNOP");
  ASSERT_TRUE(bot.setChannel(HEX16));
  ASSERT_TRUE(bot.setTrigger("abcdefghijklmno"));
  bot.setCooldown(3600);
  flushSave();
  ASSERT_EQ(fs.files[BOT_CFG_FILE].size(), (size_t)BOT_CFG_RECORD_BYTES);
  ChatBot loaded;
  loaded.load(&fs);
  EXPECT_STREQ(loaded.getTrigger(), "abcdefghijklmno");
  EXPECT_EQ(loaded.getCooldown(), 3600);
  std::string st = cli("bot");
  EXPECT_LE(st.size(), (size_t)CLI_REPLY_MAX);
  EXPECT_NE(st.find("trigger abcdefghijklmno"), std::string::npos) << st;
}

TEST_F(BotTest, V2RecordLoadsKeepsOptionsAndIsUpgraded) {
  BotCfgRecordV2 v2;
  memset(&v2, 0, sizeof(v2));
  memcpy(v2.magic, BOT_CFG_MAGIC, 4);
  v2.version = 2;
  v2.enabled = 1;
  v2.psk_len = 16;
  uint8_t key[32]; uint8_t len, hash;
  ASSERT_TRUE(parseChannelSpec(HEX16, key, &len, &hash));
  memcpy(v2.psk, key, 32);
  v2.opts = BOT_OPT_YIELD;
  v2.cooldown_s = 90;
  uint16_t crc = crc16_ccitt((const uint8_t*)&v2, sizeof(v2));
  std::vector<uint8_t> file((const uint8_t*)&v2, (const uint8_t*)&v2 + sizeof(v2));
  file.push_back((uint8_t)(crc & 0xFF));
  file.push_back((uint8_t)(crc >> 8));
  fs.files[BOT_CFG_FILE] = file;
  ChatBot loaded;
  loaded.load(&fs);
  EXPECT_TRUE(loaded.isEnabled());
  EXPECT_EQ(loaded.getOptions(), BOT_OPT_YIELD);
  EXPECT_EQ(loaded.getCooldown(), 90);
  EXPECT_EQ(loaded.getTrigger()[0], 0);
  g_mock_millis += LAZY_SAVE_DELAY_MS + 1;
  loaded.loop(&fs);
  EXPECT_EQ(fs.files[BOT_CFG_FILE].size(), (size_t)BOT_CFG_RECORD_BYTES);
}

// ---------------------------------------------------------------- heard via

// A duplicate copy of a request: same payload, different route, never
// reaches onGroupData (the mesh dedups it), only the raw-receive hook.
static void rawCopy(ChatBot& bot, const char* sender, const char* text,
                    const std::vector<uint8_t>& path, int8_t snr_q, uint8_t hash_size = 2) {
  std::string body = std::string(sender) + ": " + text;
  mesh::Packet pkt;
  pkt.setPathHashSizeAndCount(hash_size, (uint8_t)(path.size() / hash_size));
  if (!path.empty()) memcpy(pkt.path, path.data(), path.size());
  pkt.header = (uint8_t)(PAYLOAD_TYPE_GRP_TXT << PH_TYPE_SHIFT);
  pkt.payload[0] = bot.getChanHash();
  pkt.payload_len = (uint16_t)(1 + std::min<size_t>(body.size(), 60));
  memcpy(pkt.payload + 1, body.c_str(), pkt.payload_len - 1);
  pkt._snr = snr_q;
  bot.onRawRx(&pkt);
}

TEST_F(BotTest, HeardViaListsEveryRouteStrongestFirst) {
  arm();
  bot.setOption(BOT_OPT_HEARD, true);
  snr_q = 26;   // 6.5 via 5438
  feedRaw("Alice", "test", 2, { 0x1A, 0x2B, 0x54, 0x38 });
  rawCopy(bot, "Alice", "test", { 0xA8, 0xB4 }, -8);          // -2 via A8B4
  rawCopy(bot, "Alice", "test", { 0x1A, 0x2B, 0x77, 0xC1 }, -36);  // -9 via 77C1
  rawCopy(bot, "Alice", "test", { 0x99, 0x54, 0x38 }, 10, 1);  // 1-byte path ends "38": distinct
  rawCopy(bot, "Bob", "test", { 0xEE, 0xEE }, 40);             // other packet: ignored
  deliver();
  ASSERT_EQ(sends, 1);
  EXPECT_EQ(sent_text, "NodeName: @[Alice] 2h\n1A2B 5438\nheard 4x: 5438 6.5, 38 2.5, A8B4 -2, 77C1 -9");
}

TEST_F(BotTest, HeardViaSilentForASingleCopyAndKeepsBestSnrPerHop) {
  arm();
  bot.setOption(BOT_OPT_HEARD, true);
  feed("Alice", "test", 2, { 0x54, 0x38 });
  EXPECT_EQ(sent_text, "NodeName: @[Alice] 1h\n5438");   // one copy: no heard line
  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  // (a different sender: the native SHA-256 mock only mixes the first bytes)
  snr_q = -4;
  feedRaw("Bobby", "ping", 2, { 0x54, 0x38 });
  rawCopy(bot, "Bobby", "ping", { 0x54, 0x38 }, 12);   // same hop heard twice: one entry, best SNR
  rawCopy(bot, "Bobby", "ping", {}, 20);               // direct copy
  deliver();
  EXPECT_EQ(sent_text, "NodeName: @[Bobby]\nheard 3x: direct 5, 5438 3");
}

TEST_F(BotTest, HeardViaOffAndCli) {
  arm();
  feedRaw("Alice", "test", 2, { 0x54, 0x38 });
  rawCopy(bot, "Alice", "test", { 0xA8, 0xB4 }, 0);
  deliver();
  EXPECT_EQ(sent_text, "NodeName: @[Alice] 1h\n5438");   // arm() turned heard off
  EXPECT_EQ(cli("bot heard on"), "OK - heard on");
  EXPECT_TRUE(bot.hasOption(BOT_OPT_HEARD));
  EXPECT_EQ(cli("bot heard nope"), "Err - usage: bot heard on|off");
}

TEST_F(BotTest, HeardViaStaysWithinOnePacket) {
  arm();
  bot.setOption(BOT_OPT_HEARD, true);
  bot.setName("ABCDEFGHIJKLMNOP");
  std::vector<uint8_t> longpath;
  for (int i = 0; i < 40; i++) longpath.push_back((uint8_t)i);
  feedRaw("AVeryLongNameXYZ", "test", 2, longpath);
  for (int i = 0; i < 12; i++) rawCopy(bot, "AVeryLongNameXYZ", "test", { 0x10, (uint8_t)i }, (int8_t)(-50 + i));
  deliver();
  ASSERT_EQ(sends, 1);
  EXPECT_LE(sent_text.size(), (size_t)BOT_TEXT_MAX);
}

// ---------------------------------------------------------------- repeater names

static std::vector<uint8_t> key3(uint8_t a, uint8_t b, uint8_t c) {
  std::vector<uint8_t> k(32, 0x77);
  k[0] = a; k[1] = b; k[2] = c;
  return k;
}

TEST_F(BotTest, NamesReplaceHexInPathAndHeardList) {
  arm();
  bot.setOption(BOT_OPT_NAMES, true);
  bot.setOption(BOT_OPT_HEARD, true);
  bot.onRepeaterAdvert(key3(0x54, 0x38, 0x01).data(), "Ridge \xF0\x9F\x93\xA1 Top");  // emoji dropped
  bot.onRepeaterAdvert(key3(0x1A, 0x2B, 0x02).data(), "Downtown North Tower");        // shortened
  snr_q = 26;
  feedRaw("Alice", "test", 2, { 0x1A, 0x2B, 0x54, 0x38, 0x99, 0x99 });
  rawCopy(bot, "Alice", "test", { 0x54, 0x38 }, -8);
  deliver();
  EXPECT_EQ(sent_text, "NodeName: @[Alice] 3h\nDowntown Nor > Ridge Top > 9999\nheard 2x: 9999 6.5, Ridge Top -2");
}

TEST_F(BotTest, AmbiguousOneBytePrefixStaysHex) {
  arm();
  bot.setOption(BOT_OPT_NAMES, true);
  bot.onRepeaterAdvert(key3(0x38, 0x01, 0x01).data(), "Alpha");
  bot.onRepeaterAdvert(key3(0x38, 0x02, 0x02).data(), "Bravo");
  bot.onRepeaterAdvert(key3(0x41, 0x02, 0x02).data(), "Charlie");
  feed("Alice", "test", 1, { 0x38, 0x41 });
  EXPECT_EQ(sent_text, "NodeName: @[Alice] 2h\n38 > Charlie");
  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  feed("Alice", "test", 2, { 0x38, 0x02 });       // 2-byte hop resolves it
  EXPECT_EQ(sent_text, "NodeName: @[Alice] 1h\nBravo");
}

TEST_F(BotTest, NamesOffOrUnknownKeepsHexFormat) {
  arm();
  bot.onRepeaterAdvert(key3(0x54, 0x38, 0x01).data(), "Ridge Top");   // names off: not even learned
  EXPECT_EQ(bot.getNames().count(), 0);
  bot.setOption(BOT_OPT_NAMES, true);
  feed("Alice", "test", 2, { 0x1A, 0x2B, 0x54, 0x38 });              // on, but nothing known
  EXPECT_EQ(sent_text, "NodeName: @[Alice] 2h\n1A2B 5438");
}

TEST_F(BotTest, NamesUpdateEvictAndPersist) {
  arm();
  bot.setOption(BOT_OPT_NAMES, true);
  bot.onRepeaterAdvert(key3(0x01, 0x00, 0x00).data(), "First");
  bot.onRepeaterAdvert(key3(0x01, 0x00, 0x00).data(), "Renamed");
  EXPECT_EQ(bot.getNames().count(), 1);
  uint8_t hop[2] = { 0x01, 0x00 };
  EXPECT_STREQ(bot.getNames().lookup(hop, 2), "Renamed");
  for (int i = 0; i < RNAMES_SLOTS + 5; i++) {
    g_mock_millis += 10;
    char nm[12];
    snprintf(nm, sizeof(nm), "R%d", i);
    bot.onRepeaterAdvert(key3(0x80, (uint8_t)i, 0x00).data(), nm);
  }
  EXPECT_EQ(bot.getNames().count(), RNAMES_SLOTS);
  EXPECT_EQ(bot.getNames().lookup(hop, 2), nullptr);          // oldest evicted
  uint8_t newest[2] = { 0x80, (uint8_t)(RNAMES_SLOTS + 4) };
  EXPECT_STREQ(bot.getNames().lookup(newest, 2), "R68");

  g_mock_millis += LAZY_SAVE_DELAY_MS + 1;
  bot.loop(&fs);
  ASSERT_TRUE(fs.exists(RNAMES_FILE));
  RepeaterNames loaded;
  loaded.load(&fs);
  EXPECT_EQ(loaded.count(), RNAMES_SLOTS);
  EXPECT_STREQ(loaded.lookup(newest, 2), "R68");

  fs.files[RNAMES_FILE][10] ^= 0x5A;                         // corrupt: ignored
  RepeaterNames bad;
  bad.load(&fs);
  EXPECT_EQ(bad.count(), 0);
}

TEST_F(BotTest, StatsAndNamesCli) {
  EXPECT_EQ(cli("bot names off"), "OK - names off");
  EXPECT_FALSE(bot.hasOption(BOT_OPT_NAMES));
  EXPECT_EQ(cli("bot names on"), "OK - names on");
  EXPECT_EQ(cli("bot stats"), "bot stats: answered 0 (0 all), yielded 0, cooled 0, capped 0, too far 0, repeater names 0");
  EXPECT_EQ(cli("bot stats x"), "Err - usage: bot stats");
}

TEST_F(BotTest, ShortenName) {
  char out[RNAMES_NAME_MAX + 1];
  RepeaterNames::shorten("  a,b>c   d  ", out);
  EXPECT_STREQ(out, "a b c d");
  RepeaterNames::shorten("\xF0\x9F\x93\xA1", out);
  EXPECT_STREQ(out, "");
}

// ---------------------------------------------------------------- split layout

TEST_F(BotTest, SplitLayoutSummaryThenOneHopPerLine) {
  arm();
  bot.setOption(BOT_OPT_SPLIT, true);
  bot.setOption(BOT_OPT_SNR, true);
  bot.setOption(BOT_OPT_NAMES, true);
  bot.setOption(BOT_OPT_HEARD, true);
  bot.onRepeaterAdvert(key3(0x54, 0x38, 0x01).data(), "Ridge Top");
  bot.onRepeaterAdvert(key3(0x1A, 0x2B, 0x02).data(), "Downtown");
  snr_q = 26;
  feedRaw("Alice", "test", 2, { 0x1A, 0x2B, 0x54, 0x38, 0x99, 0x99 });
  rawCopy(bot, "Alice", "test", { 0xA8, 0xB4 }, -8);
  deliver();
  ASSERT_EQ(all_sent.size(), 2u);
  EXPECT_EQ(all_sent[0].first, "NodeName: @[Alice] | 3 hops | snr 6.5 | heard 2x");
  EXPECT_EQ(all_sent[0].second, 0u);
  EXPECT_EQ(all_sent[1].first, "NodeName: @[Alice]\n1A2B: Downtown\n5438: Ridge Top\n9999\nheard: 9999 6.5, A8B4 -2");
  EXPECT_EQ(all_sent[1].second, (uint32_t)BOT_SECOND_MSG_DELAY_MS);
}

TEST_F(BotTest, SplitLayoutDirectAndPingSendOneMessage) {
  arm();
  bot.setOption(BOT_OPT_SPLIT, true);
  bot.setOption(BOT_OPT_SNR, true);
  snr_q = 40;
  feed("Alice", "test");
  ASSERT_EQ(all_sent.size(), 1u);
  EXPECT_EQ(all_sent[0].first, "NodeName: @[Alice] | direct | snr 10");
  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  feed("Alice", "ping", 2, { 0x54, 0x38 });
  ASSERT_EQ(all_sent.size(), 2u);
  EXPECT_EQ(all_sent[1].first, "NodeName: @[Alice] | snr 10");
  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  feed("Alice", "help");
  EXPECT_EQ(sent_text, "Commands: ping, test, path");
  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  feed("Alice", "test", 1, { 0x54 });
  EXPECT_EQ(all_sent[all_sent.size() - 2].first, "NodeName: @[Alice] | 1 hop | snr 10");
  EXPECT_EQ(all_sent.back().first, "NodeName: @[Alice]\n54");
}

TEST_F(BotTest, SplitLayoutLongPathIsCutWithEllipsis) {
  arm();
  bot.setOption(BOT_OPT_SPLIT, true);
  bot.setOption(BOT_OPT_NAMES, true);
  std::vector<uint8_t> longpath;
  for (int i = 0; i < 64; i++) longpath.push_back((uint8_t)i);
  for (int i = 0; i < 64; i += 2) {
    char nm[12];
    snprintf(nm, sizeof(nm), "Name%02d", i);
    bot.onRepeaterAdvert(key3((uint8_t)i, (uint8_t)(i + 1), 0x00).data(), nm);
  }
  feed("Alice", "test", 2, longpath);
  ASSERT_EQ(all_sent.size(), 2u);
  EXPECT_EQ(all_sent[1].first.substr(0, 44), "NodeName: @[Alice]\n0001: Name00\n0203: Name02");
  EXPECT_LE(all_sent[1].first.size(), (size_t)BOT_TEXT_MAX);
  EXPECT_EQ(all_sent[1].first.substr(all_sent[1].first.size() - 4), "\n...");
  EXPECT_EQ(all_sent[0].first, "NodeName: @[Alice] | 32 hops");
}

TEST_F(BotTest, LayoutCli) {
  EXPECT_EQ(cli("bot layout compact"), "OK - layout compact");
  EXPECT_FALSE(bot.hasOption(BOT_OPT_SPLIT));
  EXPECT_EQ(cli("bot layout split"), "OK - layout split");
  EXPECT_TRUE(bot.hasOption(BOT_OPT_SPLIT));
  EXPECT_EQ(cli("bot layout fancy"), "Err - usage: bot layout split|compact");
}

TEST_F(BotTest, RepliesCarryRequestTimestampHintAndHashSize) {
  arm();
  // feedRaw stamps ts=12345 into the request
  g_mock_millis = 10000;
  jitter_ms = 3000;
  feedRaw("Alice", "test", 3, { 1, 2, 3 });
  g_mock_millis += 3000;
  bot.tick();
  ASSERT_EQ(sends, 1);
  EXPECT_EQ(sent_ts_hint, 12345u + 3u);
  EXPECT_EQ(sent_hash_size, 3);
  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  feed("Alice", "test");              // direct request: size 2 (fixture default)
  EXPECT_EQ(sent_hash_size, 2);
}

// ---------------------------------------------------------------- mesh time

static const uint32_t T0 = 1796000000UL;   // a plausible "now"
static const uint32_t STALE = 1715770351UL;  // boot default of a clockless board

TEST(MeshTimeTest, ThreeAgreeingNodesSetTheClockForward) {
  MeshTime mt;
  uint32_t nt = 0;
  EXPECT_FALSE(mt.onAdvert(key3(1, 0, 0).data(), T0, 1000, STALE, &nt));
  EXPECT_FALSE(mt.onAdvert(key3(2, 0, 0).data(), T0 + 30, 31000, STALE + 30, &nt));
  EXPECT_FALSE(mt.onAdvert(key3(1, 0, 0).data(), T0 + 40, 41000, STALE + 40, &nt));   // same node again: still 2
  EXPECT_TRUE(mt.onAdvert(key3(3, 0, 0).data(), T0 + 65, 61000, STALE + 60, &nt));
  EXPECT_NEAR((double)nt, (double)(T0 + 60), 6.0);
  EXPECT_EQ(mt.getSyncCount(), 1u);
}

TEST(MeshTimeTest, OneBadClockCannotMoveItAndStaleStampsAreIgnored) {
  MeshTime mt;
  uint32_t nt = 0;
  EXPECT_FALSE(mt.onAdvert(key3(1, 0, 0).data(), T0 + 900000, 1000, STALE, &nt));   // far future
  EXPECT_FALSE(mt.onAdvert(key3(2, 0, 0).data(), STALE, 2000, STALE, &nt));         // unset clock
  EXPECT_FALSE(mt.onAdvert(key3(3, 0, 0).data(), T0, 3000, STALE, &nt));
  EXPECT_FALSE(mt.onAdvert(key3(4, 0, 0).data(), T0 + 1, 4000, STALE, &nt));        // 3 votes, only 2 agree
  EXPECT_TRUE(mt.onAdvert(key3(5, 0, 0).data(), T0 + 2, 5000, STALE, &nt));
  EXPECT_NEAR((double)nt, (double)(T0 + 2), 3.0);
}

TEST(MeshTimeTest, CorrectOrAheadClockIsLeftAloneThenRecheckedLater) {
  MeshTime mt;
  uint32_t nt = 0;
  mt.onAdvert(key3(1, 0, 0).data(), T0, 1000, T0 + 5, &nt);
  mt.onAdvert(key3(2, 0, 0).data(), T0, 1000, T0 + 5, &nt);
  EXPECT_FALSE(mt.onAdvert(key3(3, 0, 0).data(), T0, 1000, T0 + 5, &nt));   // already right
  EXPECT_EQ(mt.getSyncCount(), 0u);
  // resting: nothing happens for 6 h even if the clock is now far behind
  for (int i = 4; i < 9; i++)
    EXPECT_FALSE(mt.onAdvert(key3((uint8_t)i, 0, 0).data(), T0 + 1000, 600000, STALE, &nt));
  const uint32_t later = 1000 + MESHTIME_RECHECK_MS + 1;
  mt.onAdvert(key3(1, 0, 0).data(), T0 + 30000, later, STALE, &nt);
  mt.onAdvert(key3(2, 0, 0).data(), T0 + 30000, later, STALE, &nt);
  EXPECT_TRUE(mt.onAdvert(key3(3, 0, 0).data(), T0 + 30000, later, STALE, &nt));
  EXPECT_EQ(nt, T0 + 30000);
}

TEST_F(BotTest, TimeCli) {
  EXPECT_EQ(cli("bot time off"), "OK - time off");
  EXPECT_FALSE(bot.hasOption(BOT_OPT_TIME));
  EXPECT_EQ(cli("bot time on"), "OK - time on");
  EXPECT_EQ(cli("bot time"), "Err - usage: bot time on|off");
}

// ---------------------------------------------------------------- distance, display

struct GeoBotTest : public BotTest {
  // sender north of a repeater north of the bot (made-up coordinates)
  const int32_t S_LAT = 40200000, S_LON = -100000000;
  const int32_t R_LAT = 40100000, R_LON = -100050000;
  const int32_t B_LAT = 40000000, B_LON = -100000000;

  void armGeo() {
    arm();
    bot.setOption(BOT_OPT_SPLIT, true);
    bot.setOption(BOT_OPT_NAMES, true);
    bot.setOption2(BOT_OPT2_DIST_OFF, false);
    bot.setSelfLocation(B_LAT, B_LON);
    bot.onRepeaterAdvert(key3(0x1A, 0x2B, 0x02).data(), "Downtown", R_LAT, R_LON);
  }
};

TEST_F(GeoBotTest, DistanceWhenEveryPointIsKnown) {
  armGeo();
  bot.onLocatedAdvert("Alice", S_LAT, S_LON);
  feed("Alice", "test", 2, { 0x1A, 0x2B });
  ASSERT_EQ(all_sent.size(), 2u);
  EXPECT_EQ(all_sent[0].first, "NodeName: @[Alice] | 1 hop | 14.8mi");
  EXPECT_EQ(all_sent[1].first, "NodeName: @[Alice]\n1A2B: Downtown");
}

TEST_F(GeoBotTest, UnknownSenderOrHopGivesApproximateDistance) {
  armGeo();
  EXPECT_EQ(cli("bot units km"), "OK - units km");
  feed("Alice", "test", 2, { 0x1A, 0x2B });
  EXPECT_EQ(all_sent[0].first, "NodeName: @[Alice] | 1 hop | 11.9km+");
  EXPECT_EQ(cli("bot units mi"), "OK - units mi");
  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  bot.onLocatedAdvert("Alice", S_LAT, S_LON);
  feed("Alice", "test", 2, { 0x1A, 0x2B, 0x99, 0x99 });
  EXPECT_EQ(all_sent[2].first, "NodeName: @[Alice] | 2 hops | 14.8mi+");
}

TEST_F(GeoBotTest, NothingAddedWithFewerThanTwoPointsOrWhenOff) {
  armGeo();
  feed("Alice", "test");                       // direct, sender unknown: only the bot is located
  ASSERT_EQ(all_sent.size(), 1u);
  EXPECT_EQ(all_sent[0].first, "NodeName: @[Alice] | direct");

  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  bot.onLocatedAdvert("Alice", S_LAT, S_LON);
  feed("Alice", "test");
  EXPECT_EQ(all_sent[1].first, "NodeName: @[Alice] | direct | 13.8mi");

  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  EXPECT_EQ(cli("bot dist off"), "OK - dist off");
  feed("Alice", "test", 2, { 0x1A, 0x2B });
  ASSERT_EQ(all_sent.size(), 4u);
  EXPECT_EQ(all_sent[2].first, "NodeName: @[Alice] | 1 hop");
  EXPECT_EQ(all_sent[3].first, "NodeName: @[Alice]\n1A2B: Downtown");
}

TEST_F(GeoBotTest, CompactLayoutAppendsDistanceLine) {
  armGeo();
  bot.setOption(BOT_OPT_SPLIT, false);
  bot.onLocatedAdvert("Alice", S_LAT, S_LON);
  feed("Alice", "test", 2, { 0x1A, 0x2B });
  ASSERT_EQ(all_sent.size(), 1u);
  const std::string& t = all_sent[0].first;
  EXPECT_EQ(t.substr(t.size() - 7), "\n14.8mi") << t;
}

TEST_F(GeoBotTest, RepeaterLocationSurvivesReloadAndAdvertWithoutOne) {
  armGeo();
  bot.onRepeaterAdvert(key3(0x1A, 0x2B, 0x02).data(), "Downtown");   // no location this time
  flushSave();
  RepeaterNames loaded;
  loaded.load(&fs);
  int32_t lat = 0, lon = 0;
  uint8_t hop[2] = { 0x1A, 0x2B };
  ASSERT_TRUE(loaded.location(hop, 2, &lat, &lon));
  EXPECT_EQ(lat, R_LAT);
  EXPECT_EQ(lon, R_LON);
}

TEST_F(GeoBotTest, OlderNamesFileWithoutLocationsStillLoads) {
  // version 1: 16-byte entries (3-byte key + 13-byte name)
  std::vector<uint8_t> f = { 'B', 'O', 'T', 'N', 1, 1, 0x54, 0x38, 0x01 };
  char name[13] = "Ridge Top";
  f.insert(f.end(), name, name + 13);
  uint16_t crc = crc16_ccitt(f.data(), f.size());
  f.push_back((uint8_t)(crc & 0xFF));
  f.push_back((uint8_t)(crc >> 8));
  fs.files[RNAMES_FILE].assign(f.begin(), f.end());
  RepeaterNames loaded;
  loaded.load(&fs);
  uint8_t hop[2] = { 0x54, 0x38 };
  ASSERT_NE(loaded.lookup(hop, 2), nullptr);
  EXPECT_STREQ(loaded.lookup(hop, 2), "Ridge Top");
  int32_t lat, lon;
  EXPECT_FALSE(loaded.location(hop, 2, &lat, &lon));
}

TEST_F(GeoBotTest, OptionsRoundTripAndOldRecordsMeanDefaults) {
  armGeo();
  EXPECT_EQ(cli("bot opts"), "bot opts: dist on, screen on, units mi, budget 0, maxhops 0, chan (key), test full");
  cli("bot dist off"); cli("bot screen off"); cli("bot units km");
  flushSave();
  ChatBot again;
  again.begin(&fs, this, sendFn, jitterFn);
  CliReplyBuf buf;
  botCLI(again, "opts", buf.reply());
  EXPECT_STREQ(buf.reply(), "bot opts: dist off, screen off, units km, budget 0, maxhops 0, chan (key), test full");
  EXPECT_EQ(cli("bot dist maybe"), "Err - usage: bot dist on|off");
  EXPECT_EQ(cli("bot units furlongs"), "Err - usage: bot units mi|km");
}

TEST_F(GeoBotTest, ScreenShowsCounterAndRecentTestsAndWakes) {
  char lines[4][24];
  EXPECT_EQ(bot.screenLines(lines, 4), 0);          // bot off: stock screen
  armGeo();
  ASSERT_EQ(bot.screenLines(lines, 4), 2);
  EXPECT_STREQ(lines[0], "Tests: 0 (0 all)");
  EXPECT_STREQ(lines[1], "Waiting for a test");
  EXPECT_FALSE(bot.takeScreenWake());

  snr_q = -30;
  feed("Alice", "test", 2, { 0x1A, 0x2B });
  EXPECT_TRUE(bot.takeScreenWake());
  EXPECT_FALSE(bot.takeScreenWake());
  g_mock_millis += 5 * 60000;
  snr_q = 26;
  feed("LongSenderName", "test");
  g_mock_millis += 2 * 60000 + 2000;   // replies go out after their jitter
  EXPECT_TRUE(bot.takeScreenWake());
  ASSERT_EQ(bot.screenLines(lines, 4), 3);
  EXPECT_STREQ(lines[0], "Tests: 2 (2 all)");
  EXPECT_STREQ(lines[1], "LongSend 0h 6 2m");
  EXPECT_STREQ(lines[2], "Alice 1h -7 7m");

  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  feed("Alice", "help");                            // not a test: not counted
  EXPECT_EQ(bot.getAnsweredBoot(), 2u);

  EXPECT_EQ(cli("bot screen off"), "OK - screen off");
  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  feed("Alice", "test");
  EXPECT_FALSE(bot.takeScreenWake());
  EXPECT_EQ(bot.screenLines(lines, 4), 0);
  EXPECT_EQ(bot.getAnsweredBoot(), 3u);             // still counted for `bot stats`
}

TEST_F(GeoBotTest, LifetimeCounterIsSavedRarelyAndSurvivesReboot) {
  armGeo();
  feed("Alice", "test");
  bot.loop(&fs);
  EXPECT_FALSE(fs.exists(BOT_STATS_FILE));          // not on every test: flash wear
  g_mock_millis += BOT_STATS_SAVE_MS + 1;
  bot.loop(&fs);
  ASSERT_TRUE(fs.exists(BOT_STATS_FILE));
  ChatBot again;
  again.begin(&fs, this, sendFn, jitterFn);
  EXPECT_EQ(again.getAnsweredBoot(), 0u);
  EXPECT_EQ(again.getAnsweredTotal(), 1u);
  EXPECT_EQ(cli("bot stats"), "bot stats: answered 1 (1 all), yielded 0, cooled 0, capped 0, too far 0, repeater names 1");
  fs.files[BOT_STATS_FILE][5] ^= 0x40;              // corrupt: counter restarts, nothing else breaks
  ChatBot third;
  third.begin(&fs, this, sendFn, jitterFn);
  EXPECT_EQ(third.getAnsweredTotal(), 0u);
}

TEST(GeoUtilTest, DistanceAndFormatting) {
  EXPECT_NEAR(geoDistanceM(40000000, -100000000, 41000000, -100000000), 111195.0, 50.0);
  char out[16];
  geoFormatDistance(out, sizeof(out), 1609.344 * 12.34, false);
  EXPECT_STREQ(out, "12.3mi");
  geoFormatDistance(out, sizeof(out), 950.0, true);
  EXPECT_STREQ(out, "1.0km");
}

// ---------------------------------------------------------------- review fixes

TEST_F(GeoBotTest, MentionKeepsTheWholeSenderNameIncludingEmoji) {
  armGeo();
  const char* who = "Alice \xF0\x9F\x93\xA1 Mobile Two";      // 22 bytes, one 4-byte emoji
  feed(who, "test");
  ASSERT_EQ(all_sent.size(), 1u);
  EXPECT_EQ(all_sent[0].first, std::string("NodeName: @[") + who + "] | direct");
  char lines[4][24];
  ASSERT_EQ(bot.screenLines(lines, 4), 2);
  EXPECT_STREQ(lines[1], "Alice Mo 0h 0 0m");                 // display stays plain ASCII
}

TEST_F(GeoBotTest, OverlongSenderIsCutOnACharacterBoundary) {
  armGeo();
  std::string who(30, 'x');
  who += "\xF0\x9F\x93\xA1";                                   // emoji straddles the 32-byte limit
  feed(who.c_str(), "test");
  ASSERT_EQ(all_sent.size(), 1u);
  EXPECT_EQ(all_sent[0].first, "NodeName: @[" + std::string(30, 'x') + "] | direct");
}

TEST_F(GeoBotTest, GpsJitterDoesNotRewriteTheNamesFile) {
  armGeo();
  flushSave();
  ASSERT_TRUE(fs.exists(RNAMES_FILE));
  auto before = fs.files[RNAMES_FILE];
  bot.onRepeaterAdvert(key3(0x1A, 0x2B, 0x02).data(), "Downtown", R_LAT + 300, R_LON - 400);
  flushSave();
  EXPECT_EQ(fs.files[RNAMES_FILE], before);
  bot.onRepeaterAdvert(key3(0x1A, 0x2B, 0x02).data(), "Downtown", R_LAT + 5000, R_LON);
  flushSave();
  EXPECT_NE(fs.files[RNAMES_FILE], before);
}

// ---------------------------------------------------------------- budget, max hops, log

TEST_F(GeoBotTest, AirtimeBudgetCapsRepliesAndRefills) {
  armGeo();
  EXPECT_EQ(cli("bot budget 3"), "OK - budget 3");
  char who[8];
  for (int i = 0; i < 5; i++) {                      // different names: the cooldown cannot help
    snprintf(who, sizeof(who), "%cUser", 'A' + i);
    feed(who, "ping");
    g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  }
  EXPECT_EQ(all_sent.size(), 3u);
  EXPECT_EQ(bot.getCapped(), 2u);
  g_mock_millis += BOT_BUDGET_WINDOW_MS / 3;         // one reply's worth comes back
  feed("Zed", "ping");
  EXPECT_EQ(all_sent.size(), 4u);
  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  feed("Yan", "ping");
  EXPECT_EQ(all_sent.size(), 4u);
  EXPECT_EQ(cli("bot budget 0"), "OK - budget 0");   // no limit
  for (int i = 0; i < 6; i++) {
    g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
    snprintf(who, sizeof(who), "%cMore", 'A' + i);
    feed(who, "ping");
  }
  EXPECT_EQ(all_sent.size(), 10u);
  EXPECT_EQ(cli("bot budget 61"), "Err - usage: bot budget <0..60 replies per 10 min, 0 = no limit>");
}

TEST_F(GeoBotTest, BudgetIsNotSpentByFailedOrYieldedReplies) {
  armGeo();
  cli("bot budget 1");
  fail_send = true;
  feed("Alice", "ping");
  fail_send = false;
  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  bot.setOption(BOT_OPT_YIELD, true);
  feedRaw("Bob", "ping");
  feedRaw("OtherBot", "@[Bob] snr 3");               // someone else answered first
  deliver();
  EXPECT_EQ(all_sent.size(), 0u);
  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  feed("Carol", "ping");
  EXPECT_EQ(all_sent.size(), 1u);
  EXPECT_EQ(bot.getCapped(), 0u);
}

TEST_F(GeoBotTest, MaxHopsIgnoresDistantTests) {
  armGeo();
  EXPECT_EQ(cli("bot maxhops 2"), "OK - maxhops 2");
  feed("Alice", "test", 2, { 1, 2, 3, 4, 5, 6 });    // 3 hops
  EXPECT_EQ(all_sent.size(), 0u);
  EXPECT_EQ(bot.getTooFar(), 1u);
  feed("Alice", "test", 2, { 1, 2, 3, 4 });          // 2 hops
  EXPECT_EQ(all_sent.size(), 2u);
  EXPECT_EQ(cli("bot maxhops 65"), "Err - usage: bot maxhops <0..64, 0 = any distance>");
  EXPECT_EQ(cli("bot stats"), "bot stats: answered 1 (1 all), yielded 0, cooled 0, capped 0, too far 1, repeater names 1");
}

TEST_F(GeoBotTest, BudgetAndMaxHopsPersistAndOlderRecordsGetDefaults) {
  armGeo();
  cli("bot budget 7"); cli("bot maxhops 4");
  flushSave();
  ChatBot again;
  again.begin(&fs, this, sendFn, jitterFn);
  EXPECT_EQ(again.getBudget(), 7);
  EXPECT_EQ(again.getMaxHops(), 4);

  // a v3 record (76-byte payload): same prefix, no budget fields
  auto& f = fs.files[BOT_CFG_FILE];
  std::vector<uint8_t> v3(f.begin(), f.begin() + BOT_CFG_V3_PAYLOAD_BYTES);
  v3[4] = 3;
  uint16_t crc = crc16_ccitt(v3.data(), v3.size());
  v3.push_back((uint8_t)(crc & 0xFF));
  v3.push_back((uint8_t)(crc >> 8));
  f.assign(v3.begin(), v3.end());
  ChatBot old;
  old.begin(&fs, this, sendFn, jitterFn);
  EXPECT_TRUE(old.isEnabled());
  EXPECT_EQ(old.getBudget(), BOT_DEFAULT_BUDGET);
  EXPECT_EQ(old.getMaxHops(), 0);
}

TEST_F(GeoBotTest, LogListsRecentTestsAndDetails) {
  armGeo();
  bot.setOption(BOT_OPT_HEARD, true);
  EXPECT_EQ(cli("bot log"), "bot log: no tests answered since boot");
  snr_q = 26;
  feedRaw("Alice", "test", 2, { 0x1A, 0x2B, 0x54, 0x38 });
  rawCopy(bot, "Alice", "test", { 0xA8, 0xB4 }, -8);
  deliver();
  g_mock_millis += 3 * 60000;
  snr_q = -9;
  feed("Bob", "test");
  g_mock_millis += 62000;
  EXPECT_EQ(cli("bot log"), "bot log: 1 Bob 0h -2.25 1m; 2 Alice 2h 6.5 4m");
  EXPECT_EQ(cli("bot log 2"), "2: Alice, 4m ago, 2 hops, snr 6.5, heard 2x, path Downtown > 5438");
  EXPECT_EQ(cli("bot log 1"), "1: Bob, 1m ago, direct, snr -2.25");
  EXPECT_EQ(cli("bot log 3"), "bot log: no entry 3");
  EXPECT_EQ(cli("bot log 21"), "Err - usage: bot log [<1..20>]");
  EXPECT_EQ(cli("bot log x"), "Err - usage: bot log [<1..20>]");
}

TEST_F(GeoBotTest, LogSummaryFitsOneReplyAndSaysHowManyMore) {
  armGeo();
  char who[16];
  for (int i = 0; i < BOT_LOG_SIZE + 3; i++) {
    snprintf(who, sizeof(who), "Sender%02dLong", i);
    feed(who, "test", 2, { 0x1A, 0x2B });
    g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  }
  std::string out = cli("bot log");
  EXPECT_LE(out.size(), (size_t)CLI_REPLY_MAX);
  EXPECT_EQ(out.substr(0, 28), "bot log: 1 Sender22Long 1h 0");
  EXPECT_NE(out.find(" more)"), std::string::npos) << out;
  EXPECT_EQ(cli("bot log 20").substr(0, 16), "20: Sender03Long");
}

TEST_F(GeoBotTest, SecondScreenPageShowsTheLastTestsHops) {
  armGeo();
  char lines[4][24];
  ASSERT_EQ(bot.screenLines(lines, 4, 1), 2);        // nothing answered yet: page 0 content
  EXPECT_STREQ(lines[0], "Tests: 0 (0 all)");
  snr_q = 26;
  feed("Alice", "test", 2, { 0x1A, 0x2B, 0x54, 0x38 });
  ASSERT_EQ(bot.screenLines(lines, 4, 1), 3);
  EXPECT_STREQ(lines[0], "Alice 2h 6 0m");
  EXPECT_STREQ(lines[1], "1 Downtown");
  EXPECT_STREQ(lines[2], "2 5438");
  ASSERT_EQ(bot.screenLines(lines, 4, 2), 2);        // pages alternate
  EXPECT_STREQ(lines[0], "Tests: 1 (1 all)");

  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  feed("Bob", "test", 2, { 1, 1, 2, 2, 3, 3, 4, 4, 5, 5 });
  ASSERT_EQ(bot.screenLines(lines, 4, 1), 4);
  EXPECT_STREQ(lines[1], "1 0101");
  EXPECT_STREQ(lines[2], "2 0202");
  EXPECT_STREQ(lines[3], "+3 more hops");
  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  feed("Cy", "test");
  ASSERT_EQ(bot.screenLines(lines, 4, 1), 2);
  EXPECT_STREQ(lines[1], "direct");
}

TEST_F(BotTest, FactoryDefaultsAnswerADirectTest) {
  ASSERT_TRUE(bot.setChannel("#bottest"));
  bot.setEnabled(true);
  snr_q = 40;
  feed("Alice", "test");
  ASSERT_EQ(all_sent.size(), 1u);
  EXPECT_EQ(all_sent[0].first, "NodeName: @[Alice] | direct | snr 10");
  g_mock_millis += 31000;
  feed("Bob", "test", 2, { 0x1A, 0x2B });      // "test": the summary only
  ASSERT_EQ(all_sent.size(), 2u);
  EXPECT_EQ(all_sent[1].first, "NodeName: @[Bob] | 1 hop | snr 10");
  g_mock_millis += 31000;
  feed("Carol", "path", 2, { 0x1A, 0x2B });      // "path": summary, then the hop list
  ASSERT_EQ(all_sent.size(), 4u);
  EXPECT_EQ(all_sent[3].first, "NodeName: @[Carol]\n1A2B");
}

TEST_F(GeoBotTest, TestIsBriefAndPathIsFullInBothLayouts) {
  armGeo();
  bot.setOption(BOT_OPT_HEARD, true);
  EXPECT_EQ(cli("bot test brief"), "OK - test brief");
  // each request comes from a different sender so the copies do not mix
  const char* brief_words[] = { "test", "t", "mt", "m" };
  const char* senders[] = { "Ann", "Ben", "Cat", "Dan", "Eve", "Flo" };
  int k = 0;
  for (const char* w : brief_words) {
    all_sent.clear();
    const char* who = senders[k++];
    feedRaw(who, w, 2, { 0x1A, 0x2B });
    rawCopy(bot, who, w, { 0xA8, 0xB4 }, -8);
    deliver();
    ASSERT_EQ(all_sent.size(), 1u) << w;
    EXPECT_EQ(all_sent[0].first, std::string("NodeName: @[") + who + "] | 1 hop | 7.4mi+ | heard 2x") << w;
    g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  }
  const char* full_words[] = { "path", "p" };
  for (const char* w : full_words) {
    all_sent.clear();
    const char* who = senders[k++];
    feed(who, w, 2, { 0x1A, 0x2B });
    ASSERT_EQ(all_sent.size(), 2u) << w;
    EXPECT_EQ(all_sent[1].first, std::string("NodeName: @[") + who + "]\n1A2B: Downtown") << w;
    g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  }
  cli("bot trigger hello");
  all_sent.clear();
  feed("Gus", "hello", 2, { 0x1A, 0x2B });        // the custom word behaves like "test"
  EXPECT_EQ(all_sent.size(), 1u);
  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;

  bot.setOption(BOT_OPT_SPLIT, false);            // compact layout
  bot.setOption2(BOT_OPT2_DIST_OFF, true);
  all_sent.clear();
  feed("Hal", "test", 2, { 0x1A, 0x2B });
  ASSERT_EQ(all_sent.size(), 1u);
  EXPECT_EQ(all_sent[0].first, "NodeName: @[Hal] 1h");
  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  feed("Ivy", "path", 2, { 0x1A, 0x2B });
  EXPECT_EQ(all_sent[1].first, "NodeName: @[Ivy] 1h\nDowntown");

  EXPECT_EQ(cli("bot test full"), "OK - test full");
  g_mock_millis += BOT_MIN_INTERVAL_MS + 1;
  feed("Jo", "test", 2, { 0x1A, 0x2B });
  EXPECT_EQ(all_sent[2].first, "NodeName: @[Jo] 1h\nDowntown");
  EXPECT_EQ(cli("bot test loud"), "Err - usage: bot test brief|full");
}

TEST_F(GeoBotTest, ScreenWakesWhenTheTestArrivesNotWhenTheReplyIsSent) {
  armGeo();
  feedRaw("Alice", "test");
  EXPECT_TRUE(bot.takeScreenWake());      // before the reply's delay has run out
  EXPECT_EQ(all_sent.size(), 0u);
  deliver();
  EXPECT_EQ(all_sent.size(), 1u);
  EXPECT_FALSE(bot.takeScreenWake());     // nothing touches the display at transmit time
}

TEST_F(BotTest, HashtagChannelNameIsKeptAndShownButAKeyIsNot) {
  EXPECT_EQ(cli("bot opts"), "bot opts: dist on, screen on, units mi, budget 20, maxhops 0, chan (none), test brief");
  EXPECT_EQ(cli("bot chan #bottest").substr(0, 11), "OK - chan h");
  EXPECT_EQ(cli("bot opts"), "bot opts: dist on, screen on, units mi, budget 20, maxhops 0, chan #bottest, test brief");
  flushSave();
  ChatBot again;
  again.begin(&fs, this, sendFn, jitterFn);
  EXPECT_STREQ(again.getChanName(), "#bottest");

  cli((std::string("bot chan ") + HEX16).c_str());
  EXPECT_EQ(cli("bot opts"), "bot opts: dist on, screen on, units mi, budget 20, maxhops 0, chan (key), test brief");
  cli("bot chan off");
  EXPECT_EQ(cli("bot opts"), "bot opts: dist on, screen on, units mi, budget 20, maxhops 0, chan (none), test brief");
}

TEST_F(BotTest, OlderRecordGainsTheChannelNameWhenTheSameChannelIsSetAgain) {
  ASSERT_TRUE(bot.setChannel("#bottest"));
  bot.setEnabled(true);
  flushSave();
  // rewrite as a v4 record (80-byte payload): no channel name
  auto& f = fs.files[BOT_CFG_FILE];
  std::vector<uint8_t> v4(f.begin(), f.begin() + BOT_CFG_V4_PAYLOAD_BYTES);
  v4[4] = 4;
  uint16_t crc = crc16_ccitt(v4.data(), v4.size());
  v4.push_back((uint8_t)(crc & 0xFF));
  v4.push_back((uint8_t)(crc >> 8));
  f.assign(v4.begin(), v4.end());
  ChatBot old;
  old.begin(&fs, this, sendFn, jitterFn);
  EXPECT_TRUE(old.isEnabled());
  EXPECT_EQ(old.getBudget(), BOT_DEFAULT_BUDGET);
  EXPECT_STREQ(old.getChanName(), "");
  ASSERT_TRUE(old.setChannel("#bottest"));          // same key as before
  EXPECT_STREQ(old.getChanName(), "#bottest");
}

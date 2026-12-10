# Chat Bot

**Think twice before enabling a bot.** Every reply costs airtime for everyone on
the mesh, and most channels do not need one. If you do enable it, give the bot
its own channel with no other bots on it: two responders to the same message
just add noise.

This document describes the bot as built into this repository's
`simple_repeater` firmware, on top of stock MeshCore. The bot was first written
for the [jhuebert/MeshCore](https://github.com/jhuebert/MeshCore) fork and is
carried here with its extensions.

The chat bot is an opt-in `simple_repeater` feature that answers common `#test`
chatter from the repeater itself. It needs no companion, no internet and no
contact table: it uses only the path of the packet it just received. It is
**off by default**: a node that has not enabled it behaves exactly like stock
firmware.

## What it replies to

Matching is case-insensitive and exact: the whole message, after trimming
leading and trailing whitespace, must equal a trigger. Words that merely
contain a trigger, such as `multitest`, `testing 123` or `multipath`, get no
reply.

| Exact message | Reply |
|---|---|
| `path`, `p` | mention line with hop count + the received path |
| `test`, `mt`, `t`, `m` | mention line with hop count only (`bot test full` makes these the same as `path`) |
| `ping` | mention line only |
| `help`, `h` | `Commands: ping, test, path` |
| anything else | no reply |

Example replies, with `bot name TestBot` and a sender named Alice whose packet
arrived over three 2-byte path hashes:

```
TestBot: @[Alice] 3h
1234 5438 A8B4
```

```
TestBot: @[Alice]
```

```
Commands: ping, test, path
```

A direct (0-hop) request prints `0h` on the first line and `direct` in place of
path bytes. The path bytes are grouped by the *sender's* Path Hash Size setting:
a 1-byte-path sender gets `1A 2B 3C` and a 2-byte-path sender gets `1A2B 3C4D`.

Path replies include the hop count as `Nh`, taken from the received packet
(and, with `bot snr on`, the last-hop SNR; see below).
Long path lists are cut to fit the reply and end with `...`, so the count can
exceed the groups shown. There is deliberately no time in the reply: the repeater's RTC is UTC
(confusing on a local mesh). SNR is optional (`bot snr`) and is only the last
leg of the route, not an end-to-end measurement.

The reply is flooded on the repeater's default scope (like its own adverts),
delayed 1–3 s so it does not collide with the original packet's relay burst.

## Test bot additions

This tree adds these options on top of the original bot. All are runtime CLI
settings saved in `/bot_cfg` (a stock v1 record loads and is upgraded in
place, keeping these defaults):

| Option | Default | What it does |
|---|---|---|
| `bot snr on\|off` | on | Appends the received packet's SNR to `test` and `ping` replies, e.g. `TestBot: @[Alice] 3h snr 6.5`. This is the **last hop only**: the SNR of the repeater (or, on a `0h` request, the sender) this node heard directly. |
| `bot yield on\|off` | on | The reply waits inside the bot for its 1-3 s jitter instead of going straight into the outbound queue. If another bot's reply that mentions the same sender (`@[Alice`) is heard on the channel first, ours is dropped. Two bots on one channel then cost one reply, not two. |
| `bot layout split\|compact` | split | **split**: a one-line summary (`TestBot: @[Alice] \| 3 hops \| snr 6.5 \| heard 2x`), then, about 2.5 s later, a second message with one hop per line (`1A2B: Downtown`, `5438: Ridge Top`, unknown hops as bare hex) and a `heard:` line. The second message is skipped when there is nothing to list (direct, or ping heard once). A long list ends with `...`. **compact**: the single message described above. `help` is always one message. |
| `bot time on\|off` | on | Clock from the mesh: after boot (and every 6 h) the node sets its clock from the timestamps in signature-verified adverts once 3 different nodes agree within 10 minutes. The clock only moves forward, by at least 2 minutes. Needs the bot to be on. |
| `bot heard on\|off` | on | "Heard via": every copy of the request that reached this node (the mesh normally drops duplicates; the bot counts them first) is listed by last hop with its best SNR, strongest first: `heard 3x: 5438 6.5, A8B4 -2, direct 9`. Only added when more than one copy arrived; at most 6 hops listed. |
| `bot names on\|off` | on | Path hops and heard-via hops are shown by repeater name (learned from signature-verified repeater/room adverts, shortened to 12 chars, saved in `/bot_names`, 64 kept) instead of hex, joined by ` > `. A hop stays hex when unknown or when two known repeaters share that prefix. |
| `bot trigger <word>` | none | One extra trigger word (1-15 chars, no spaces, case-insensitive) answered exactly like `test`. The built-in triggers keep working. `bot trigger` or `bot trigger off` clears it. |
| `bot test brief\|full` | brief | **brief**: `test`, `t`, `m`, `mt` and the custom trigger get the summary only (one message, no hop list and no heard-via list; the summary still says `heard 2x`). `path` and `p` always get the full reply. **full**: every alias gets the full reply. |
| `bot dist on\|off` | on | Distance: when at least two points of the route have a known location, the path length is added (`\| 12.3mi` in the split summary, its own line in compact). Points are the sender (from its advert, matched by name, last 16 in RAM), each hop (from repeater/room adverts, saved with the names) and this node (`set lat` / `set lon`). A trailing `+` (`12.3mi+`) means at least one point, usually the sender, had no known location: the figure covers only the known stretch, so the real path is at least that long. |
| `bot units mi\|km` | mi | Unit for the distance. |
| `bot screen on\|off` | on | Boards with a display show `Tests: <since boot> (<all time>)` and the last three answered tests (`<sender> <hops>h <snr> <age>`) below the node name, and the display wakes for 20 s on each answered test. Off restores the stock screen. The all-time count is saved to `/bot_stats` at most every 30 minutes. |
| `bot budget <0..60>` | 20 | Airtime budget: at most this many answered requests in any 10 minutes, whoever sends them (a token bucket: full at boot, one refills every 10 min / N). A request over budget is ignored. A reply that was yielded or failed to send does not count. `0` = no limit. |
| `bot maxhops <0..64>` | 0 | `test` requests that arrived over more hops than this are ignored. `0` = any distance. `ping` and `help` are not affected. |
| `bot cooldown <0..3600>` | 30 | Per-sender cooldown in seconds: the same sender label gets at most one reply per window (last 8 senders remembered). `0` turns it off. The 5 s global gate still applies. |

`bot stats` counts tests answered (since boot and all time), replies dropped
by yield and triggers ignored by the cooldown since boot, and how many
repeater names are known:

```
bot stats: answered 4 (212 all), yielded 2, cooled 5, capped 0, too far 1, repeater names 23
```

`capped` and `too far` count requests ignored by the budget and by `maxhops`.

`bot log` lists the answered tests since boot (the last 20, newest first, as
many as fit one reply), and `bot log <n>` shows one with its path:

```
bot log: 1 Bob 0h -2.25 1m; 2 Alice 2h 6.5 4m
2: Alice, 4m ago, 2 hops, snr 6.5, heard 2x, path Downtown > 5438
```

The log is kept in RAM only. On a board with a display, a button click while
the screen is on switches to a second page with the last test's hops, one per
line.

`bot opts` shows the remaining options. `chan` is the name of a hashtag
channel, `(key)` for a private channel (its key is never shown) or `(none)`:

```
bot opts: dist on, screen on, units mi, budget 20, maxhops 0, chan #mytest, test brief
```

The status line:

```
bot: on, name TestBot, chan h=1A, trigger (none), layout split, snr on, heard on, names on, yield on, time on, cooldown 30s
```

## Setup

1. Set the channel: either a hashtag name (the PSK is derived from it exactly
   as the companion apps derive it) or a raw key:

   ```
   bot chan #nmb
   bot chan 0123456789ABCDEF0123456789ABCDEF
   ```

2. Optionally give the bot a name (1–16 characters). Without one it uses the
   repeater's node name, or `bot` if the node has no name:

   ```
   bot name TestBot
   ```

3. Turn it on:

   ```
   bot on
   ```

`bot chan off` clears the key but keeps the name and the on/off setting. The
channel name is not stored: the status line shows the 1-byte channel hash.

## CLI reference

```
bot                            status line
bot on | off                   enable/disable replies (config preserved)
bot name <text> | bot name     set reply name (1..16 chars; bare = node name)
bot chan #<name>               derive the key from a hashtag channel name
bot chan <psk-hex>             set the key from 32 or 64 hex digits
bot chan off                   clear the channel (receipt disabled)
bot trigger <word> | bot trigger   extra trigger word, answered like test (bare = clear)
bot snr on | off               last-hop SNR in test/ping replies
bot layout split | compact     summary + hop list, or one message
bot heard on | off             list every route a request arrived by
bot time on | off              set the clock from the mesh after boot
bot names on | off             repeater names instead of hex in paths
bot test brief | full          what "test" replies with (path is always full)
bot dist on | off              path length in replies when locations are known
bot units mi | km              distance unit
bot screen on | off            test counter and recent tests on the display
bot budget <0..60>             answered requests per 10 minutes (0 = no limit)
bot maxhops <0..64>            ignore tests from farther away (0 = any)
bot log [<n>]                  answered tests since boot; one in detail
bot opts                       show dist, screen, units, budget, maxhops
bot stats                      answered/yield/cooldown counters, known names
bot yield on | off             drop our reply if another bot answers first
bot cooldown <0..3600>         per-sender cooldown in seconds (0 = off)
```

Status:

```
bot: on, name TestBot, chan h=1A
bot: off, name (node), chan (none)
```

Errors:

```
Err - usage: on|off|name|chan|trigger|test|layout|snr|heard|names|yield|time|dist|screen|units|cooldown|budget|maxhops|opts|log|stats
Err - name must be 1..16 chars
Err - usage: chan #<name>|<psk-hex> | chan off
Err - chan name must be 1..15 chars
Err - psk must be 32 or 64 hex digits
```

## Rate limiting and persistence

There is a global gate: at most one reply every 5 seconds, and only one reply
waiting at a time. A second trigger inside that window gets silence. On top of
that, `bot cooldown` limits each sender label to one reply per window. There
is no hourly cap and there are no rate-limit messages.

The config is saved to `/bot_cfg` a few seconds after an edit. The rate timer,
the sender cooldown list, a waiting reply and the yield/cooldown counters are
RAM-only: a reboot clears them, so a trigger immediately after boot can be
answered. No other state is persisted.

## Interactions

- **Repeat off**: the bot works the same with `set repeat off`; decryption and
  replies do not depend on forwarding. Fresh installs start with repeat off.
- **Adverts**: fresh installs send no 2-minute zero-hop adverts; flood adverts
  still go out every `flood.advert.interval` hours.
- **Remote admin**: every `bot` command also works from a remote admin login.
- **Timestamps**: a board with no clock chip boots with a date in the past.
  `bot time` fixes that from the mesh within minutes to hours, and the setup
  page sets the clock on every connect. Meanwhile a reply is never stamped
  earlier than its request, so apps show it at the right time.
- **Path hash size**: replies flood with the requester's path hash size
  (1, 2 or 3 bytes), so they travel the way the request did whatever this
  node's own `path.hash.mode` is.
- **Split layout sender**: the hop-list message starts with the bot's name
  and mentions the requester again (`TestBot: @[Alice]`, then the hops), because
  apps show the text before the first `: ` as the sender, and so both messages
  notify the person who asked.

## Limits

One channel, fixed reply text, flooded replies only. No DMs, no contact-name
lookups, no editable messages, no telemetry or weather commands, and no
scheduled or unsolicited messages. Sender names are unauthenticated display
labels. They are not identities.

# MeshCore test bot (stand-alone, on the radio)

A channel "test bot" that runs **on the LoRa board itself**: no Raspberry Pi,
no companion app, no internet. Someone sends `test` on your test channel and
the node answers with a quick summary, then the hops one per line:

```
TestBot: @[Alice] | 3 hops | snr 6.5 | heard 2x
```
```
1A2B: Downtown
5438: Ridge Top
A8B4
heard: Ridge Top 6.5, Hospital -2
```

This is stock [MeshCore](https://github.com/meshcore-dev/MeshCore) repeater
firmware (currently `repeater-v1.19.0`) plus a channel test bot. The bot began
in the [jhuebert/MeshCore](https://github.com/jhuebert/MeshCore) fork (see
[BOT.md](./BOT.md)); this tree carries it onto upstream MeshCore and improves
it for shared community channels:

1. **Two-message replies** (`bot layout split|compact`, default split): a
   quick summary, then one hop per line with repeater names.
1. **Last-hop SNR in replies** (`bot snr on|off`, default on).
1. **"Heard via" route report** (`bot heard on|off`, default on): every copy
   of the test that reached the bot, by last hop and signal.
1. **Repeater names** (`bot names on|off`, default on): names learned from
   repeater adverts replace hex codes in the path.
2. **Yield to other bots** (`bot yield on|off`, default on). Our reply is held
   for its random 1-3 s delay; if another bot's answer to the same sender is
   heard first, ours is dropped. Two bots on one channel then cost one reply.
3. **Per-sender cooldown** (`bot cooldown <s>`, default 30 s), so one person
   spamming `test` cannot keep the bot transmitting.
1. **Distance** (`bot dist on|off`, `bot units mi|km`, default on): the path
   length in the summary when node locations are known from adverts.
1. **Test counter on the display** (`bot screen on|off`, default on): tests
   answered and the last three, with no airtime cost.
1. **Airtime budget and hop limit** (`bot budget <n>`, default 20 per 10
   minutes; `bot maxhops <n>`): a hard cap that name changes cannot dodge.
1. **Test log** (`bot log`): the last 20 answered tests, in the admin console.
4. **Custom trigger word** (`bot trigger <word>`), answered like `test`.
5. **Repeat is off by default** on a fresh install, so the node is a bot only.
   `set repeat on` makes it a repeater too.
6. Settings persist and older `/bot_cfg` files upgrade in place.
7. A CI workflow that runs the bot's unit tests and builds repeater firmware
   for Heltec V4 / V4 TFT / V3 and RAK4631; tags publish a release.

## Easiest: the web page

Open **https://jaycollett.github.io/meshcore-testbot/** in Chrome or Edge on a
computer, plug the board in over USB, and follow the four steps: flash,
connect, fill in the form (node name, password, radio preset, test channel,
trigger word, repeat on/off), and try it. The page talks to the node over
Web Serial; nothing is sent anywhere else. The page lives in
[`web/index.html`](./web/index.html) and is published with each release.

## Flashing by hand (Heltec V4)

1. Get `heltec_v4_repeater-<version>-merged.bin` from Releases (or the
   workflow run's artifacts).
2. First install, with the board on USB (hold BOOT while plugging in if it
   is not detected):

   ```
   pip install esptool
   esptool --chip esp32s3 erase-flash
   esptool --chip esp32s3 write-flash 0x0 heltec_v4_repeater-<version>-merged.bin
   ```

   A web flasher that accepts a custom ESP32 `.bin` works too; use the
   merged image and erase first.
3. Later updates can use the plain (non-merged) `.bin`.

## Setup by hand (serial console or remote admin CLI)

```
password <new admin password>         # change the default first
set name <node name>
set radio <freq>,<bw>,<sf>,<cr>      # your mesh's preset
bot chan #<channel-name>              # hashtag channel, or: bot chan <32/64 hex key>
bot trigger <word>                    # optional extra trigger, e.g. radiocheck
bot name <reply name>                 # optional, 1-16 chars
bot on
bot                                   # status
```

For a hashtag channel the key is derived from the name exactly as the
companion apps do (the first 16 bytes of SHA-256 of the name including `#`).
For a private channel, copy the hex key from the app's channel share screen.

Repeat starts **off** on a fresh install (an upgrade keeps your saved
setting). `set repeat on` makes the node a repeater as well; `get repeat`
shows the current state. The bot answers either way, because channel
decryption happens whether or not the node forwards.

## Etiquette

* Use a dedicated test channel, never a busy chat or public channel.
* Only exact, whole-message triggers are answered (`test`, `ping`, `path`,
  `t`, `p`, `m`, `mt`, `help`, and your `bot trigger` word); `testing 123`
  and other bots' replies are not.
* At most one reply every 5 s, one per sender per cooldown window, and none
  when another bot already answered.
* Ask your local mesh group before putting a bot on a shared channel.

## Development

The bot lives in `examples/simple_repeater/` (`ChatBot*`, `RepeaterNames*`,
and the small helpers `CliUtil.h`, `KeyedChannel.h`, `PersistUtil.h`).
Hooks into the stock repeater are kept to a few lines in `MyMesh.cpp`
(group-channel lookup and receive, pre-dedup receive, adverts, CLI, loop),
so moving to a new upstream release is a short rebase.

```
pio test -e native_bot     # bot unit tests
bash build.sh build-firmware heltec_v4_repeater   # needs FIRMWARE_VERSION set
```

License: MIT, same as MeshCore (see `license.txt`).

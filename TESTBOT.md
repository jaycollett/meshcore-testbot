# MeshCore test bot (stand-alone, on the radio)

A channel "test bot" that runs **on the LoRa board itself**: no Raspberry Pi,
no companion app, no internet. Someone sends `test` on your test channel and
the node answers with who it heard, how many hops the message took, the path,
and the last-hop SNR:

```
TestBot: @[Alice] 3h snr 6.5
1A2B 5438 A8B4
```

This is a fork of [jhuebert/MeshCore](https://github.com/jhuebert/MeshCore)
(itself a fork of [MeshCore](https://github.com/meshcore-dev/MeshCore)), whose
`simple_repeater` firmware already has an opt-in chat bot (see
[BOT.md](./BOT.md)). This tree improves that bot for shared community channels:

1. **Last-hop SNR in replies** (`bot snr on|off`, default on).
2. **Yield to other bots** (`bot yield on|off`, default on). Our reply is held
   for its random 1-3 s delay; if another bot's answer to the same sender is
   heard first, ours is dropped. Two bots on one channel then cost one reply.
3. **Per-sender cooldown** (`bot cooldown <s>`, default 30 s), so one person
   spamming `test` cannot keep the bot transmitting.
4. Settings persist and stock `/bot_cfg` files upgrade in place.
5. A CI workflow that runs the bot's unit tests and builds repeater firmware
   for Heltec V4 / V4 TFT / V3 and RAK4631; tags publish a release.

## Flashing (Heltec V4)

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
3. Later updates can use the plain (non-merged) `.bin`, or the fork's OTA
   (see [OTA.md](./OTA.md)).

## Setup (serial console or remote admin CLI)

```
password <new admin password>         # change the default first
set name <node name>
set radio <freq>,<bw>,<sf>,<cr>      # your mesh's preset
set repeat off                        # bot only; leave on to also repeat
bot chan #<channel-name>              # hashtag channel, or: bot chan <32/64 hex key>
bot name <reply name>                 # optional, 1-16 chars
bot on
bot                                   # status
```

For a hashtag channel the key is derived from the name exactly as the
companion apps do (the first 16 bytes of SHA-256 of the name including `#`).
For a private channel, copy the hex key from the app's channel share screen.

`set repeat off` keeps the bot from also acting as a repeater. The bot still
answers, because channel decryption happens whether or not the node forwards.

## Etiquette

* Use a dedicated test channel, never a busy chat or public channel.
* Only exact, whole-message triggers are answered (`test`, `ping`, `path`,
  `t`, `p`, `m`, `mt`, `help`); `testing 123` and other bots' replies are not.
* At most one reply every 5 s, one per sender per cooldown window, and none
  when another bot already answered.
* Ask your local mesh group before putting a bot on a shared channel.

## Development

```
pio test -e native_bot     # bot unit tests
bash build.sh build-firmware heltec_v4_repeater   # needs FIRMWARE_VERSION set
```

License: MIT, same as MeshCore (see `license.txt`).

# 📡 MeshCore Test Bot

**A MeshCore node that answers "test", with no phone, computer or internet needed.**

[![Test bot firmware](https://github.com/jaycollett/meshcore-testbot/actions/workflows/testbot.yml/badge.svg)](https://github.com/jaycollett/meshcore-testbot/actions/workflows/testbot.yml)
[![Latest release](https://img.shields.io/github/v/release/jaycollett/meshcore-testbot?label=firmware)](https://github.com/jaycollett/meshcore-testbot/releases/latest)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](./license.txt)

<p align="center">
  <img src="docs/img/testbot-chat.svg" alt="Someone sends 'test' on the channel; the bot replies with hop count, signal, the repeaters by name, and every route it heard" width="760">
</p>

<p align="center">
  <a href="https://jaycollett.github.io/meshcore-testbot/"><b>🔌 Flash and set up from your browser</b></a> ·
  <a href="https://github.com/jaycollett/meshcore-testbot/releases/latest">⬇️ Download firmware</a> ·
  <a href="./TESTBOT.md">📖 Full guide</a>
</p>

---

## Why this exists

When you set up a new MeshCore node, the first question is always **"is anyone hearing me?"** Usually you post `test` in a channel and hope a person replies. At 2 AM, or on a quiet mesh, nobody does.

A **test bot** answers every time. Its reply tells you:

| You learn | From |
|---|---|
| ✅ Your message got out and reached the bot | that you got a reply at all |
| 🔁 How many repeaters it went through | `2 hops` |
| 📶 How strong the last hop was | `snr 6.5` (dB) |
| 🗺️ Which repeaters carried it, **one per line, by name** | `1A2B: Downtown` / `5438: Ridge Top` |
| 🕸️ **Every route** your test took, not just the first | `heard: Ridge Top 6.5, Hospital -2` |

The reply comes as **two messages**: a one-line summary you can read at a glance, then the hop list. Prefer a single message? `bot layout compact`.

Most MeshCore bots today are Python programs on a Raspberry Pi, with a radio attached and the whole thing kept running. This one **runs on the radio itself**. Flash a cheap board, give it power and an antenna, and leave it there.

It also shows things other bots can't. A test usually reaches the bot by several routes at once. The mesh normally throws the extra copies away, but this bot **counts them first** and reports each route. You see how much redundancy you really have, not just one lucky path. And because it learns repeater names from their announcements, the hop list reads `1A2B: Downtown` instead of a bare `1A2B`.

## How it works

```mermaid
sequenceDiagram
    participant You as 📱 You
    participant R as 📡 Repeaters
    participant Bot as 🤖 Test bot node
    You->>R: "test" on the test channel
    R->>Bot: relayed (path + hop count recorded)
    R-->>Bot: more copies via other routes (counted, not discarded)
    Note over Bot: waits 1–3 s at random<br/>(drops its reply if another bot answers first)
    Bot->>R: "@[You] | 2 hops | snr 6.5 | heard 2x"
    Bot->>R: "1A2B: Downtown / 5438: Ridge Top / heard: ..."
    R->>You: reply arrives
```

## Get started in 4 steps

> You need a Heltec V4 (V3 and V4 TFT work too), a USB data cable, and Chrome or Edge on a computer.

1. **Open the setup page:** **https://jaycollett.github.io/meshcore-testbot/**
2. **Flash.** Pick your board and click *Flash firmware*.
3. **Connect and fill in the form.** It asks for the node name, an admin password, the radio preset, your test channel and an optional trigger word.
4. **Try it.** Send `test` on the channel from your own node and wait for the reply.

That's it. The page talks to the board over USB in your browser, and your settings go only to your node.

<details>
<summary><b>Prefer the command line?</b></summary>

Flash `heltec_v4_repeater-<version>-merged.bin` from [Releases](https://github.com/jaycollett/meshcore-testbot/releases/latest) with `esptool`, then over the serial console (115200 baud):

```
password <new admin password>
set name <node name>
set radio 910.525,62.5,7,5          # your mesh's preset
bot chan #my-test-channel            # or: bot chan <32/64-hex private key>
bot trigger radiocheck               # optional extra word
bot on
bot                                  # show status
```

See [TESTBOT.md](./TESTBOT.md) for every option.
</details>

## What it answers

| Message (whole message, any case) | Reply |
|---|---|
| `test` · `t` · `m` · `mt` · *your trigger word* | `@[You] \| 2 hops \| snr 6.5 \| heard 2x` (one short message) |
| `path` · `p` | the same summary, then a second message with the hop list |
| `ping` | `@[You] \| snr 6.5` |
| `help` | `Commands: ping, test, path` |
| anything else, including `testing 123` | *(nothing)* |

## Built to be a good neighbor

A bot on a shared channel spends everyone's airtime, so this one is careful:

- 🤫 **Yields to other bots.** If another bot answers you first, this one stays quiet.
- ⏱️ **Rate limited.** It sends at most one reply every 5 s, and each person gets one reply per 30 s (adjustable).
- 🪣 **Airtime budget.** However many people ask, and whatever names they use, it answers at most 20 tests in any 10 minutes (adjustable). You can also have it ignore tests from more than a set number of hops away.
- 🎯 **Exact matches only.** It never answers chatter, its own replies or other bots' replies.
- 🚫 **Quiet, bot-only default.** A fresh install neither repeats traffic nor sends the 2-minute local announcements. It still announces itself across the mesh every couple of days so it shows up on maps. Turn repeating on only if your mesh wants another repeater there.

> Please ask your local mesh group before you put a bot on a shared channel, and use a channel meant for testing.

## Settings at a glance

| Setting | Default | Change with |
|---|---|---|
| Bot on/off | off until set up | `bot on` / `bot off` |
| Test channel | none | `bot chan #name` or `bot chan <hex key>` |
| Extra trigger word | none | `bot trigger <word>` |
| Reply name | node name | `bot name <name>` |
| What `test` replies with | summary only | `bot test brief\|full` (`full` = same as `path`) |
| Reply layout | two messages | `bot layout split\|compact` |
| Signal (SNR) in replies | on | `bot snr on\|off` |
| List every route ("heard via") | on | `bot heard on\|off` |
| Repeater names instead of hex | on | `bot names on\|off` |
| Yield to other bots | on | `bot yield on\|off` |
| Set the clock from the mesh | on | `bot time on\|off` |
| Show distance (when locations are known) | on, miles | `bot dist on\|off`, `bot units mi\|km` |
| Show the test counter and last tests on the screen | on | `bot screen on\|off` |
| Per-person cooldown | 30 s | `bot cooldown <0–3600>` |
| Airtime budget (tests answered per 10 minutes) | 20 | `bot budget <0–60>`, 0 = no limit |
| Farthest test answered | any distance | `bot maxhops <0–64>`, 0 = any |
| Also act as a repeater | off | `set repeat on\|off` |

All of these are also in the setup page's form, and settings survive a reboot. The setup page can also download the form as a file and load it again, to copy a setup to another node or restore it later (the admin password and private channel keys are never put in the file).

## Using the command line

The setup page is the easy way, but every setting is also a short text command. There are two ways to type them.

**Over USB.** Plug the board in and open a serial terminal at 115200 baud. The MeshCore web flasher has a console, or use any terminal program (`screen`, PuTTY, the Arduino serial monitor). Close the setup page first, since only one program can use the port. Type a command and press Enter.

**Over the air.** In the MeshCore app, find the bot node in your contacts, log in with its admin password and open its command line. This works from anywhere your radio can reach the node, so you never have to climb up to it. Change the default password first with `password <new password>`.

Then type commands exactly as shown in the table above. A typical first setup:

```
set name TestBot          give the node a name
bot chan #mytest          answer on this hashtag channel
bot on                    start answering
```

See what is set, then change one thing at a time:

```
bot                       show the main settings
bot opts                  show distance, screen and units
bot stats                 tests answered and other counters
bot log                   the last tests: who, hops, signal, how long ago
bot log 2                 one of them in detail, with its path

bot trigger hello         also answer the word "hello"
bot trigger off           remove the extra word
bot layout compact        one message instead of two
bot heard off             stop listing every route
bot units km              distance in kilometres
bot screen off            go back to the normal screen
bot cooldown 60           one reply per person per minute
bot budget 10             answer at most 10 tests per 10 minutes
bot maxhops 4             ignore tests from more than 4 hops away
```

Every command answers with `OK - ...` or with `Err - usage: ...` showing the right form. `on|off` in the table means type one of the two, for example `bot snr off`. Changes take effect at once and are saved, so there is no need to reboot. For distance, also give the node its location with `set lat 40.12` and `set lon -100.12` (the node shares that location in its announcements).

The full list with every detail is in [BOT.md](./BOT.md).

## Supported boards

| Board | Setup page | Firmware file |
|---|---|---|
| Heltec V4 | ✅ | `heltec_v4_repeater-*-merged.bin` |
| Heltec V4 with TFT | ✅ | `heltec_v4_tft_repeater-*-merged.bin` |
| Heltec V3 | ✅ | `Heltec_v3_repeater-*-merged.bin` |
| RAK4631 (nRF52) | config only | `RAK_4631_repeater-*.uf2` (drag onto the USB drive) |

### RAK4631

The setup page cannot flash a RAK4631, but flashing it takes a minute and the page still does the settings.

1. Download `RAK_4631_repeater-<version>.uf2` from the [latest release](https://github.com/jaycollett/meshcore-testbot/releases/latest).
2. Plug the board in over USB and double-press its reset button. A USB drive appears on your computer.
3. Drag the `.uf2` file onto that drive. The board restarts with the new firmware.
4. Open the [setup page](https://jaycollett.github.io/meshcore-testbot/), skip step 1 (flash), press **Connect** and fill in the form as for any other board. The `bot` commands work too (see [Using the command line](#using-the-command-line)).

Good to know:

- The `.zip` in the release is the same firmware for updating over Bluetooth with the nRF DFU app, if the board is somewhere you cannot plug in.
- A bare RAK4631 has no screen, so the on-screen test counter does not apply. `bot stats` and `bot log` show the same information.
- Updating later is the same drag-and-drop. Your settings are kept.

## FAQ

**Is this companion firmware?** No. It's repeater firmware with the bot built in, which is why it runs on its own. Keep your phone's companion node as it is and flash a second board for the bot.

**How does it know the distance?** From locations in announcements: the sender's, each repeater's and the bot's own (set it on the setup page under Advanced, or with `set lat` and `set lon`). The summary then ends with the path length, for example `| 12.3mi`. A trailing `+`, as in `12.3mi+`, means "at least": some point, usually the person testing, had no known location, so only the known stretch is counted. Nothing is added when fewer than two points are known. It adds a few characters to a message the bot sends anyway.

**What does the screen show?** On boards with a display: the number of tests answered since power-up and in total, plus the last three (who, hops, signal, how long ago). The screen lights for 20 seconds when a test is answered. Press the button while it is lit to see the last test hop by hop; press again to go back.

**Why is the SNR only the "last hop"?** The bot can only measure the radio it heard directly. For a direct message (`0h`) that's you. Otherwise it's the last repeater on the path.

**Why are some hops still hex codes?** Names come from repeater announcements (adverts). Many repeaters only announce across the mesh every 12 to 48 hours, so names fill in over the first day. They're saved, so they survive a reboot. A hop stays hex when two known repeaters share the same short code, because then the bot can't tell them apart.

**Does it need its clock set after every reboot?** No. Boards like the Heltec have no clock battery, so they wake up with an old date. The bot sets its own clock once three other nodes on the mesh agree on the time, and until then it stamps each reply with the time of the test it's answering. No time zone setting is needed, because MeshCore apps show times in your phone's zone.

**Hashtag or private channel?** Both work. Hashtag channel keys come from the name. For a private channel, copy the hex key from the MeshCore app's channel share screen.

**Can I change it remotely?** Yes. Log in to the node as an admin from the MeshCore app and use the same `bot ...` commands.

## Credits

Built on stock [MeshCore](https://github.com/meshcore-dev/MeshCore) repeater firmware, so it stays close to upstream and easy to update. The on-radio chat bot itself began in [jhuebert/MeshCore](https://github.com/jhuebert/MeshCore) ([BOT.md](./BOT.md)). This project adds "heard via" route reports, repeater names, the SNR reply, yield-to-other-bots, per-person cooldown, custom trigger word, a quiet bot-only default and the browser setup page.

MIT licensed, like MeshCore.

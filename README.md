# Followup — voice notes on the Waveshare ESP32-S3-ePaper-3.97

Followup is a place to capture your thoughts — whether it's an idea, a to-do, or just a note. Record what's on your mind at that light-bulb moment, before it slips away, and Followup helps you organize it afterward. The device talks directly to an OpenAI-compatible speech-to-text API (for example Groq Whisper) and to any OpenAI-compatible LLM you configure, and writes every capture as a clean Markdown note to the SD card. No server of your own is needed.

It runs on the [Waveshare ESP32-S3-ePaper-3.97](https://docs.waveshare.com/ESP32-S3-ePaper-3.97), so your thoughts live on a quiet, always-on screen you can place anywhere — a constant, low-interruption reminder instead of one more notification buried in your phone.

## About this fork (`notas-voz`)

This is a personal fork for the Waveshare ESP32-S3-ePaper-3.97, built on the FolloUp lineage below. Changes in this fork:

- **Direct AI providers:** OpenAI-compatible transcription (Groq Whisper by default, language hint) and any OpenAI-compatible LLM (`/chat/completions`), each with its own URL, model and key, configured in the portal. Replaces the Ollama/Diction pair of the base fork.
- **Markdown notes on the SD card** (`components/note_service`), in the spirit of [forrest-notes](https://github.com/Forrest404/forrest-notes): one note per transcript in `notas/`, regenerated in place, with a `notas` console command to retry.
- **Spanish and accented text** on screen (Latin-1 glyphs and UTF-8 rendering) and accented file names on the SD card.
- **60 s recordings** (was 10 s).
- **Memory:** the HTTPS workers run on PSRAM stacks and mbedTLS uses software AES, because with Wi-Fi up no 8 KB block of internal RAM is left (`task_start_failed`).
- **CrossPoint-style refreshes:** partial refreshes inside a screen; a cleaning refresh only on a menu change once the panel has run enough partials, using the vendor fast clean (`0x22 = 0xD7`, `0x1A = 0x6A`) as CrossPoint's HALF refresh does on this board; lock/unlock uses it too. The full waveform is kept for boot and Settings → force refresh.
- **Wi-Fi with several access points on one SSID:** retries the strongest AP and ignores weak ones, instead of falling back to a −86 dBm AP after the first WPA3 timeout.
- **Several saved Wi-Fi networks:** up to five, most recently used first; boot, reconnects and wake join the strongest one in range. Networks added from the portal, the device's Wi-Fi page or `wifi-join` are added to the list (a known one only updates its password); the portal lists them with a Forget button, and the console has `wifi-list` and `wifi-forget "SSID"`. Leaving the password blank for a saved network reuses the saved one. Passwords stay in the device's NVS.
- **Buttons like the other firmware on this board** (Chroninkle, CrossPoint, Launcher): BOOT/PWR tap is Back, a double press locks, holding records; the rocker middle is the only select key, and held 3 s it goes back to Launcher or opens the shutdown confirmation (PWR never reaches the ESP32 on this board).
- **Sleep that actually happens** (the original model, fixed as [Chroninkle](https://github.com/mach1na/chroninkle) did on this board): locking puts the panel to sleep at once and ignores motion until a button press, so light sleep follows 30 min later; Wi-Fi is stopped for light sleep (it ran with power save off the whole time); BOOT/PWR wakes a locked board straight to the previous screen. See [Sleep](#sleep).
- **Temperature and humidity:** Settings shows the onboard SHTC3 sensor (read every 30 s, never blocking the UI), with `CONFIG_FOLLOWUP_SHTC3_TEMPERATURE_OFFSET_TENTHS` to trim its warm bias next to the SoC and charger.
- **Setup access point with a password per board:** generated on first boot and kept in NVS; the screen shows SSID, password and URL whenever the access point turns on. The portal is where the AI keys are typed, so it is no longer an open network.
- **Why a transcription failed** is kept with the recording and shown on its Details page, instead of only in a passing toast.
- **Stability fixes** from Chroninkle and ingmiguel: a larger `input_callbacks` stack (page entry overflowed it), OTG initialises the SD card like the app mount, and the boot log names the reset reason.
- **Updates from this fork's releases:** Settings → Updates (or `ota check` on the console) looks for a newer release on GitHub. Installed on its own, the board downloads and installs it, and rolls back if the new image fails before Wi-Fi connects or five minutes pass; under Launcher it only says which version is out. See [Updates and releases](#updates-and-releases).
- **Lock screen picture:** a BMP from the SD card instead of the clock, which stops while the panel sleeps; it shares CrossPoint's sleep images. See [Lock screen picture](#lock-screen-picture).
- **Runs under [Launcher](https://github.com/bmorcelli/Launcher)** next to CrossPoint: the app image stays within FolloUp's 3.2 MB Launcher slot (the release script refuses a bigger one), the rocker held 3 s goes back to Launcher, and updates under Launcher only report the new version. See [Under Launcher](#under-launcher).
- **Remote testing:** screenshots from any build, and button presses and sleep control from a test build, over the USB console. See [Remote testing](#remote-testing).
- **Followed upstreams and a release checklist:** a fixed checker for the forks this one draws from, pinned component versions and smoke tests before every release. See [Maintaining this fork](#maintaining-this-fork).

See [Credits and license](#credits-and-license).

## One-Sentence Positioning

**Followup is a voice-first thought-capture companion on always-on ePaper: record ideas, to-dos, and notes in the moment, have them transcribed and turned into Markdown notes and summaries by the AI providers you choose, and keep the ones that matter in front of you as stickies.**

## What It Is Suitable For

- Capturing a sudden idea by voice at the light-bulb moment, before it's forgotten
- Jotting quick to-dos and notes hands-free while you're in the middle of something else
- Keeping a small, always-visible set of follow-ups on a desk, fridge, or wall
- Revisiting past ideas later to decide what's still worth pursuing
- Anyone who wants their thoughts organized without living inside another app on their phone

## Key Features

### 1. Capture at the Light-Bulb Moment

Press record and speak. Every capture starts as a voice recording, tagged as an **Idea**, a **To-do**, or a **Note**, so you can get the thought down the instant it arrives without stopping to type.

### 2. Transcription, Markdown Notes and Summaries

Once a recording is saved, the device sends it to an OpenAI-compatible transcription endpoint (Groq Whisper by default, with a language hint), then asks your LLM (any `/chat/completions` provider) to turn the transcript into a clean Markdown note: title, one-line summary, tidy text, tasks as checkboxes, tags, an optional dated event, and the verbatim transcript in a folded callout. Notes land in `notas/` on the SD card, ready for Obsidian. The same LLM writes the on-device summaries.

Each provider has its own URL, model and API key, entered in the setup portal. See [AI providers](docs/local-ai-service.md) and [Markdown notes](docs/markdown-notes.md).

### 3. Everything Stored on Your SD Card

Recordings, transcripts, and summaries are stored locally on the device's SD card. Your thoughts stay with you, on your own storage.

### 4. Vibe-Check Your Ideas

Ideas don't all age well. Review each one and decide whether it's still a vibe worth keeping — or something to trash so you can move on with a clear head.

### 5. Follow Up on Tasks and Notes

Mark a task or note as a follow-up to keep it on your radar. Followup helps you stay on track and focused on what actually needs doing next.

### 6. Display Your Follow-Ups as Stickies

Pin your follow-ups to the ePaper display as sticky notes. Because the screen is always on and low-power, they stay in front of you as a constant, gentle reminder.

## Typical Applications

| Application | Description |
| --- | --- |
| Idea | Capture a spark by voice and revisit it later with a vibe check |
| To-do | Record a task hands-free and follow up until it's done |
| Note | Keep a quick thought or reminder, transcribed and summarized |
| Follow-up | Flag the items that matter so they stay top of mind |
| Stickies | Display your active follow-ups on the ePaper as always-on reminders |
| Markdown notes | Get every capture as a tidy note in `notas/` on the SD card, ready for Obsidian |
| Summaries | Let your LLM condense long recordings into a glanceable summary |

## Brief Specifications

Followup runs on the [Waveshare ESP32-S3-ePaper-3.97](https://docs.waveshare.com/ESP32-S3-ePaper-3.97).

| Item | Information |
| --- | --- |
| Product Name | Followup (on ESP32-S3-ePaper-3.97) |
| Product Type | Voice-capture notes app on an ePaper terminal |
| MCU | ESP32-S3R8, dual-core Xtensa LX7 up to 240MHz |
| Memory | 8MB PSRAM, 16MB flash |
| Screen | 3.97-inch black-and-white ePaper, 800 x 480, SSD1677 controller |
| Interaction | Buttons only — this board has no touchscreen (see [Controls](#controls)) |
| Connectivity | 2.4GHz Wi-Fi (802.11 b/g/n), Bluetooth 5 (LE) |
| Audio | ES8311 codec, onboard microphone, NS4150B amplifier, speaker header |
| Sensors | QMI8658 6-axis IMU, PCF85063 real-time clock, SHTC3 temperature and humidity |
| Power | AXP2101 PMIC, 3.7V lithium battery (MX1.25 connector), USB-C charging |
| Storage | microSD card (recordings, transcripts, summaries) |
| AI | Any OpenAI-compatible speech-to-text API (Groq Whisper by default) and any OpenAI-compatible LLM, called directly from the device |

## Controls

Followup is driven by a rocker, the BOOT button and the PWR button. On this board **PWR and BOOT reach the ESP32 on the same line (GPIO0)**: the AXP2101 never reports PWR presses to the firmware (neither through its IRQ line nor its latched status registers), so both buttons behave the same. Holding PWR does not power the board off either: the PMIC is set to cut power after a 6 s hold, but while the board is on it never sees the key, on battery or USB (checked on 2026-12-11 with a test firmware that logged every PMIC interrupt and the power-off source register). To switch off, use the shutdown confirmation (rocker middle held 3 s, standalone). Switching off is a deep sleep, not a PMIC power-off: after a PMIC power-off only PWR turns this board on, and PWR holds GPIO0 low while the ESP32 starts, so it boots into ROM download mode. Hold BOOT about two seconds to turn the board back on; a short press is ignored and it goes back to sleep.

| Control | Action |
| --- | --- |
| Rocker up / down | Move the selection; hold to repeat |
| Rocker middle | Select / confirm (the only select key) |
| Rocker middle, held 3 s and released | Under [Launcher](https://github.com/bmorcelli/Launcher): go back to Launcher (see below). Standalone: open the shutdown confirmation |
| BOOT or PWR, tap | Back: leave the list, card or scroll you have entered; with nothing entered, Details returns to its list and any other page to Home. It closes the keyboard, a sticky note and confirmations (as "Cancel"); pickers ignore it. While locked, it unlocks |
| BOOT or PWR, double press | Lock the screen and put the panel to sleep, or unlock |
| Any key while the panel sleeps | Only wakes it; BOOT/PWR on a locked board also unlocks, straight to the previous screen |
| BOOT or PWR, press and hold | Record — recording starts on the hold and stops when you let go |
| BOOT, held about 2 s while off | Turn on (a short press is ignored). If the battery ran flat, plug in USB instead |

Going back to Launcher follows Launcher's own boot settings, which its bootloader reads from the
shared NVS namespace `launcher` (the same logic as CrossPoint's "exit to Launcher"):

- **"GPIO on boot starts Launcher" set** (for example Up): the bootloader only looks at that key, so
  the screen asks you to hold it; after 0.3 s the board restarts with the key still held and
  Launcher opens. Any other button, or 10 s without the key, cancels.
- **No boot key, "DeepSleep starts Launcher" on**: the board restarts through a 1 ms deep sleep,
  which the bootloader treats as "open Launcher".
- **No boot key, "DeepSleep starts Launcher" off**: only a power-on opens Launcher; the screen says
  so.

## Sleep

The original Followup model ([docs/auto-sleep.md](docs/auto-sleep.md)), with the fixes Chroninkle
made on this same board:

- **Display sleep** after 3 min without motion or button presses: the panel sleeps with its last
  image and a sleep icon in the status bar. Motion or a button wakes it.
- **Light sleep** after 30 min: Wi-Fi is stopped first (Chroninkle `651c4e1`; it otherwise runs
  with power save off), blockers are checked again right before sleeping (`d5da012`), and BOOT/PWR
  wakes the board where it was, reconnecting Wi-Fi.
- **Locking** (BOOT/PWR tap) paints the lock screen and puts the panel to sleep at once; while
  locked, motion neither wakes it nor resets the countdown, so light sleep follows 30 min after
  locking (`aeab123`). The lock screen clock stops while the panel sleeps, so a picture from the
  SD card replaces it when there is one (see below).
- **Waking a locked board with BOOT/PWR** unlocks it straight to the previous screen in one
  refresh. Other buttons only wake it to the lock screen.
- Sleep waits for recording, saving, playback, transcription, summaries, the Markdown note worker,
  SD writes, the SD exposed over USB, the Wi-Fi access point and time sync.
- The AXP2101 IRQ line (GPIO38) is only armed as a wake source when it reads high: it stays low
  while any PMIC interrupt is pending, which would end light sleep at once.

Without locking, the countdown depends on the IMU staying still; vibrations reset it.

## Lock screen picture

The lock screen shows a picture from the SD card, with the battery and Wi-Fi row on top, and
falls back to the clock when there is none. FolloUp looks for, in order:

1. `bloqueo/*.bmp`: FolloUp's own folder.
2. `sleep.bmp`, then `.sleep/*.bmp` and `sleep/*.bmp`: CrossPoint's custom sleep images, so the
   pictures already on the card for CrossPoint work here too.

With several pictures, each lock picks a different one at random. Pictures are uncompressed BMP
at 1, 2, 4, 8, 16, 24 or 32 bits per pixel, up to 4 megapixels. They are fitted to the 480 x 800
screen without cropping (white margins), landscape ones turned to portrait, and dithered to black
and white, so 480 x 800 portrait BMPs look best. A file that cannot be read is skipped. Reading a
480 x 800 picture adds a fraction of a second to locking.

## Product Value Summary

The value of Followup is a quiet, always-visible place to catch your thoughts and keep the important ones in front of you. Instead of losing an idea to a forgotten note app or burying a task in a notification stream, you speak it in the moment, let the providers you chose turn it into text, a Markdown note and a summary, and keep everything on your SD card.

Ideas get a vibe check so you only carry forward what still matters. Tasks and notes become follow-ups so you stay on track. And the ones you care about most sit on the ePaper as stickies — a steady, low-interruption reminder of what's next.

## Build and flash

Use ESP-IDF **v5.5.4**, target **esp32s3**, and the existing `build/` directory:

```sh
./scripts/idf.sh build
./scripts/idf.sh -p /dev/cu.usbmodem3101 flash monitor
```

`scripts/idf.sh` uses `$IDF_PATH`, or `~/.espressif/v5.5.4/esp-idf` by default.
Optional build-time provider defaults (no keys) can go in an untracked
`sdkconfig.notas`; start from [`sdkconfig.notas.example`](sdkconfig.notas.example):

```sh
cp sdkconfig.notas.example sdkconfig.notas
./scripts/idf.sh -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.notas" build
```

On first boot, join the device's `Followup-XXXXXX` Wi-Fi network with the password
shown on screen (each board generates its own on first boot and keeps it in NVS) and
open `http://192.168.4.1` to save home Wi-Fi, the AI provider keys and the time zone.
Settings persist in NVS. Later, Settings → Access Point reopens the portal; while the
device is also on your Wi-Fi it is reachable at its home IP address too.
Add more Wi-Fi networks the same way (up to five are kept; the strongest one in range
is used), or from the USB console with `wifi-join "SSID" password`.

[`scripts/flash-waveshare.sh`](scripts/flash-waveshare.sh) finds the board by its USB
serial number (its MAC), backs up the whole flash, erases it and flashes the build — the
erase is required when coming from CrossPoint, whose partition table differs. It is for a
standalone install; under Launcher see [Under Launcher](#under-launcher). To update
only the app of a standalone install and keep Wi-Fi and keys, write `build/folloup_sticky.bin` at `0x20000` and
`build/ota_data_initial.bin` at `0xf000`: after an over-the-air update the board may be
running from the second slot, and the reset `otadata` sends it back to the first.

If USB disappears or flashing cannot connect, hold BOOT while reconnecting USB,
then release it. After flashing, reconnect normally if it remains in download mode.

This fork includes a startup memory fix: the retained 48 KB display image lives
in PSRAM, leaving internal RAM for Wi-Fi and task stacks. The live image and SPI
DMA staging buffer remain in internal RAM.

### Under Launcher

On a board running [Launcher](https://github.com/bmorcelli/Launcher), FolloUp is one more app
in Launcher's own partition table, next to CrossPoint for example:

- **Install or update:** copy `folloup-notas-ws397-ota.bin` from a release (or
  `build/folloup_sticky.bin`) to the SD card and install it from Launcher. Wi-Fi, keys and
  settings stay in the NVS.
- **Over USB:** write the app image at FolloUp's slot only, whose offset Launcher's partition
  list shows. Never write at `0x10000`, which is Launcher itself, and do not use
  `scripts/flash-waveshare.sh`, which erases the whole flash.
- **Size:** FolloUp's slot is 3.2 MB (`0x320000`). The image is at 96 % of it (1.1.1), so new
  features and dependency updates are checked against it; `release.py` refuses an image that
  does not fit.
- **Going back to Launcher:** see [Controls](#controls). The update check only reports
  new versions here; FolloUp never writes to the flash Launcher manages.

## Updates and releases

Releases are published on [this fork's releases page](https://github.com/dcarnicer/folloup-notas/releases)
with four files:

| File | Use |
|---|---|
| `folloup-notas-ws397-ota.bin` | The app image. Copy it to the SD card and install it from Launcher, or let the board install it over the air |
| `folloup-notas-ws397-full.bin` | Bootloader, partition table and app. Flash it at `0x0` over USB to install the fork on its own (this replaces Launcher or anything else on the board) |
| `folloup-notas-ws397-version.txt` | The version, read by the update check |
| `SHA256SUMS.txt` | Checksums of the three files above |

Settings → Updates (or `ota check` on the USB console) compares the running version with the
latest release:

- **Installed on its own:** if a newer one exists, a card offers to install it. The board
  downloads it into the other app slot, restarts into it and keeps it once Wi-Fi connects (or
  after five minutes up); a new image that crashes before that rolls back to the previous one.
- **Under Launcher:** the check only tells you the version; install it from Launcher.
  FolloUp never writes to the flash Launcher manages.

The version lives in [`version.txt`](version.txt). Local builds report it as
`X.Y.Z-dev+<commit>`, older than the release `X.Y.Z`, so a board with a local build is offered
the published release. To publish one, bump `version.txt`, commit and push, then:

```sh
python3 scripts/release.py 1.2.0             # builds in a clean worktree and checks the image
python3 scripts/release.py 1.2.0 --publish   # also tags v1.2.0 and creates the GitHub release
```

The release is built from the committed tree with
[`sdkconfig.notas.example`](sdkconfig.notas.example), never with local configuration, and
without the test hooks. The update check follows the approach of ingmiguel's fork and of
CrossPoint: GitHub's `releases/latest/download/` links, so publishing a release is all it
takes.

## Remote testing

As with CrossPoint's test builds, the board can be driven from a computer over its USB
console with [`scripts/folloup_serial.py`](scripts/folloup_serial.py):

```sh
python scripts/folloup_serial.py screenshot /tmp/screen.png   # any build
python scripts/folloup_serial.py key boot                     # test build: BOOT tap
python scripts/folloup_serial.py key fn long 3000             # test build: rocker held 3 s
python scripts/folloup_serial.py awake off                    # test build: let it sleep
python scripts/folloup_serial.py cmd status
```

`screenshot` is in every build. Pressing buttons (`key boot|fn|up|down
[click|double|long [ms]]`) and `awake [on|off]` need the test build, which layers
[`sdkconfig.test`](sdkconfig.test) on the usual defaults in its own build directory:

```sh
./scripts/idf.sh -B build-test -D SDKCONFIG=build-test/sdkconfig \
    -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.notas;sdkconfig.test" build
```

The test build starts held awake (`awake on`): light sleep drops the S3's USB link and the
console with it, so an ordinary build cannot be reached while it sleeps. Run the script
with a Python that has pyserial (the ESP-IDF environment does); it finds the board by its
USB serial number and opens the port without resetting it.

## Maintaining this fork

### Upstreams

`python3 scripts/check_upstreams.py` fetches the projects this fork draws from and lists the
commits after the last reviewed one of each (`scripts/upstreams.json`): the original author's
current project and first FolloUp, the Waveshare port this fork comes from, and the forks on
this board (alexkibler, Chroninkle, renjith100, ingmiguelfernando). Ports keep their original
authorship and are credited below. The rules are in [AGENTS.md](AGENTS.md#upstreams-notas-voz).

### Dependencies

ESP-IDF v5.5.4 and these components from the
[ESP Component Registry](https://components.espressif.com). `dependencies.lock` is not
tracked, so the constraints are what a release resolves:

| Component | Constraint | Used by | Notes |
|---|---|---|---|
| `espressif/esp_codec_dev` | `~1.6.2` | `audio_hal` | ES8311 at 16 kHz with a 256x MCLK; since 1.6 an unsupported MCLK/rate fails the open |
| `espressif/esp_audio_codec` | `~2.7.0` | `system_sound_service` | Only MP3 is decoded (sound cues); the G.726 and MS ADPCM codecs added in 2.7 are off in `sdkconfig.defaults` |
| `espressif/button` | `~4.2.3` | `button_service` | GPIO buttons without its power-save mode |
| `espressif/esp_tinyusb` | `^2.0.0` | `storage_service` | SD card over USB (OTG); 3.x is a new major, not adopted yet |

### Releases

Every release follows [docs/release-checklist.md](docs/release-checklist.md): sources,
dependencies, version, a dry run and smoke tests on the board before anything is published.

## Credits and license

This firmware is GPL-3.0, like the project it derives from. It stands on the work of:

- **[ALXV Labs — alxv2016/folloup-sticky](https://github.com/alxv2016/folloup-sticky)** (branch `folloup-waveshare`): the original Followup firmware, UI, drivers and Waveshare port. GPL-3.0.
- **[alexkibler/folloup-sticky](https://github.com/alexkibler/folloup-sticky/tree/codex/waveshare-local-ai)** (branch `codex/waveshare-local-ai`): the configurable local-AI service this fork evolved from, and the startup memory fix.
- **[ingmiguelfernando/folloup-waveshare](https://github.com/ingmiguelfernando/folloup-waveshare)**: UTF-8 text rendering with Latin-1 glyphs (commit `c1265af`), the SHTC3 temperature and humidity sensor (`701d2aa`, `16481a5`), the OTG SD card init (`eb113b9`), and the design of over-the-air updates from GitHub releases (`68920c7`: release assets, confirming a new image once Wi-Fi connects, the sleep blocker), reworked here as a check the user starts, and the Wi-Fi and setup-portal fixes adapted from `4111a83`, `c6e3a24`, `d1c8432` and `957a647` (Wi-Fi driver out of IRAM, 64-character hex passwords, the portal answering before the radio restarts, the setup AP on the router's channel, a scan no longer cancelling the portal's connect, a per-device setup AP password), all with their original authorship.
- **[renjith100/folloup-sticky](https://github.com/renjith100/folloup-sticky/tree/waveshare-fixes)** (branch `waveshare-fixes`): the diagnosis and approach for PSRAM worker stacks and software AES (`54f8022`, `73ca44d`), reimplemented here for the AI services of this fork, and the playback worker on a PSRAM stack and the transcribe start log (`938a249`, `d91fbb4`, `1dc3ae5`, included with their original authorship).
- **[mach1na/chroninkle](https://github.com/mach1na/chroninkle)**: the idea of partial-refresh navigation (`88022c8`), its research notes on this panel's waveforms, the sleep fixes `651c4e1`, `d5da012` and `aeab123`, the `input_callbacks` stack and AXP2101 power-off fixes (`4d27200`, `78e2773`) and the persisted transcription failure reason (`18890d9`), all included with their original authorship, plus the synchronous lock paint idea from `cc45f78`.
- **[CrossPoint Reader](https://github.com/crosspoint-reader/crosspoint-reader)** and **[Free-Ink/freeink-sdk](https://github.com/Free-Ink/freeink-sdk)**: the refresh policy and the Waveshare 3.97 HALF-refresh sequence used as reference; CrossPoint's SD card locations for custom sleep images, reused for the lock screen picture; its release-based firmware updates, the model for this fork's.
- **[Forrest404/forrest-notes](https://github.com/Forrest404/forrest-notes)** (MIT): the idea and shape of the AI-cleaned Markdown note.
- **[Waveshare](https://github.com/waveshareteam/ESP32-S3-ePaper-3.97)** and **[78/xiaozhi-esp32](https://github.com/78/xiaozhi-esp32)**: board documentation and examples used to understand the hardware.

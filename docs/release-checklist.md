# Release checklist (notas-voz)

Every release of this fork goes through these steps in order. Nothing is pushed, tagged or
published without the maintainer's go-ahead, and no upstream or dependency change reaches a
release without the smoke tests below passing on the board.

## 1. Sources

```sh
python3 scripts/check_upstreams.py          # read-only; --all lists every new commit
```

Port or reject each new commit (see [AGENTS.md](../AGENTS.md#upstreams-notas-voz)), keep the
original authorship, credit it in the README and move the source's `baseline` forward with a
note in `reviewed` (`scripts/upstreams.json`). The original author's current project
(`alxvlabs-folloup`) is a rewrite: port ideas by hand, never cherry-pick.

Branches other than the tracked ones (`chroninkle/v2-dev`, `alxvlabs/e-ink-starter-template`,
...) are not followed; check them only when a tracked branch points to them.

## 2. Dependencies

`dependencies.lock` is not tracked, so a release resolves the managed components from the
constraints in each `idf_component.yml`. See [Dependencies](../README.md#dependencies) for the
current list. To update them:

1. Look up the newer versions on the [ESP Component Registry](https://components.espressif.com).
   Stay within the major version; a new major (`esp_tinyusb` 3.x, `esp_codec_dev` 2.x) is a
   port of its own.
2. Read each component's `CHANGELOG.md` from the current version to the new one, looking for
   behaviour changes in what this firmware uses (codec open, I2C, GPIO buttons, USB MSC, MP3
   decoding).
3. Raise the constraint, build and compare the app size with the previous release: the image
   must fit FolloUp's 3.2 MB slot under Launcher. `release.py` refuses a bigger one and prints
   the percentage.
4. New features a component turns on by default and this firmware does not use (codecs,
   for example) go off in `sdkconfig.defaults`, with a comment saying why.

ESP-IDF itself stays on v5.5.4 unless a release is about moving it.

## 3. Version and dry run

Bump [`version.txt`](../version.txt) (patch for fixes and dependency updates, minor for new
features) and commit. Then build the assets from the committed tree:

```sh
python3 scripts/release.py X.Y.Z            # dist/vX.Y.Z, nothing leaves the computer
```

## 4. Smoke tests on the board

Run them first on the test build (remote keys and screenshots, see
[Remote testing](../README.md#remote-testing)), then flash the release image and repeat the
ones marked **release image**. The board finds itself by its USB serial number; download mode
is entered automatically (`--before default_reset`) and left with `--after watchdog_reset`
(`hard_reset` leaves this board in the esptool stub).

Under Launcher, write FolloUp's image only at FolloUp's slot (look up its offset in
Launcher's partition list). Never write at `0x10000`: that is Launcher.

| Area | Test | How | Pass |
|---|---|---|---|
| Boot | Boots, logs the reset reason, no panic | Serial log | **release image** |
| Status | Wi-Fi, SD card, AI and heap | `cmd status` | All up, heap similar to the previous release |
| Display | Home, a menu change, a partial move | `screenshot`, `key up`, `key down`, `key fn` | Clean images, no ghosting after the cleaning refresh |
| Buttons | BOOT tap = back, double = lock/unlock, FN only select | `key boot`, `key boot double`, `key fn` | As in [Controls](../README.md#controls) |
| Back to Launcher | FN held 3 s | `key fn long 3000` | Asks for the Launcher boot key (or shutdown when standalone) |
| Microphone | Record, save, transcribe 5 s | `cmd capture-test` | WAV on the SD card, transcript back |
| Sound cues | Hold BOOT to record a note | `key boot long 4000` | Start and stop cues play, the review plays the take |
| AI | Providers reachable, LLM answers | `cmd ai-check`, `cmd ai-test` | Both OK |
| Markdown note | Note from the capture above | `cmd notas`, then look in `notas/` | Note written, accented name intact |
| Wi-Fi | Saved networks, reconnect | `cmd wifi-list`; turn the access point off and on | Joins the strongest saved network again |
| Setup portal | AP and portal | Settings → Access Point | Toast with SSID and password; portal also at the home IP |
| SD over USB | OTG mode | Settings → Enable OTG, then Disable OTG | The card mounts on the computer and back on the board |
| Sensors | Battery, charging, SHTC3 | Settings | Plausible values |
| Lock picture | Lock with a BMP in `bloqueo/` | `key boot double` | The picture, battery and Wi-Fi row |
| Shutdown | Standalone: FN held 3 s, confirm; then tap BOOT, then hold BOOT about 2 s; once on battery | By hand (the USB port goes away while off) | A tap leaves it off; the hold boots it with Wi-Fi and sound cues; it never lands in download mode (**release image**) |
| Sleep | Display sleep at 3 min, light sleep at 30 min, wake | Normal build, `awake off` on the test build | Wakes to the previous screen and reconnects Wi-Fi (**release image**) |
| Updates | Check against GitHub | `cmd ota status`, `cmd ota check` | Under Launcher: only reports the version |
| Launcher install | Install `folloup-notas-ws397-ota.bin` from the SD card with Launcher | Launcher | Boots and keeps Wi-Fi and keys (**release image**) |

Leave the board on the normal build (`build/`) at the end, never on the test build.

## 5. Publish

With the maintainer's go-ahead only:

```sh
git push fork notas-voz
python3 scripts/release.py X.Y.Z --publish  # tags vX.Y.Z, pushes the tag, creates the release
```

Boards installed on their own see the release in Settings → Updates; under Launcher, copy the
OTA image to the SD card and install it from Launcher.

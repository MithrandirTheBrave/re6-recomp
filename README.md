# Resident Evil 6 for Android (re6-recomp)

[简体中文](README.zh-CN.md)

The **Nintendo Switch version of Resident Evil 6**, running natively on Android: the game's own ARM64 code runs on the
phone's CPU, its graphics (NVN) are translated to Vulkan, and the Switch's system services are answered by an Android
implementation. No CPU is emulated, so it runs much faster than an emulator.

> This project contains **no game files, game code or keys**. You dump the game you own from your own Switch.

Based on [mhrise-recomp](https://github.com/klark231/mhrise-recomp) (IamWilmar's and klark231's Monster Hunter Rise
port), changed to run Resident Evil 6.

---

## Quick start

1. **Dump the game**: the `exefs` and `romfs` of Resident Evil 6, **base 1.0.0 or the 1.0.2 update** (1.0.2 adds motion
   aiming), from your own Switch ([how](#1-the-game-files)).
2. **Install the app**: `re6port-vX.Y.Z.apk` from [Releases](https://github.com/MithrandirTheBrave/re6-recomp/releases);
   check its SHA-256.
3. **First start**: allow file access → pick the game folder → pick a data folder → pick a GPU driver
   ([details](#2-install-and-first-start)).
4. **Play.** The first time you reach a new area there's a short hitch while shaders build; after that it's cached.

---

## Devices

**Android 11+ on ARM64**, and about **19 GB** for the game files. Tested so far on two Snapdragon devices:

| Device | Chip / GPU | Driver to use | How it runs |
|---|---|---|---|
| Lenovo Legion Y700 (TB323FU) | Snapdragon SM8850 / Adreno 840 | **Mesa Turnip v27.0.0 (A8xx)** | Capped at 90 fps: 90 most of the time, the 70s in scenes with lots of lights; 720p (1280×800 with fullscreen fit) |
| AYN Odin 2 | Snapdragon 8 Gen 2 / Adreno 740 | **Qualcomm system driver** | Steady 60 fps at 720p (the screen's limit) |

About drivers:
- **Try Turnip first on Adreno 8xx, the system driver first on Adreno 7xx.** On the Y700 the system driver drops
  frames, makes the menus slow and flickers lights; on the Odin 2 Turnip gets 43–51 fps in the heaviest scenes.
- On Qualcomm's system driver the app keeps "extended dynamic state" and "dynamic vertex input" off, whatever the
  settings say: with them on, that driver draws models wrong.
- Turnip isn't shipped with the app; import it yourself as a `.zip` (AdrenoTools format).
- Other GPUs, from players' reports (not tested here): a Mali-G615 (Dimensity 8350) runs at 40–50 fps at 720p, so
  turn on Low-end mode there; a Samsung Xclipse 550 showed a black screen at the title video until v0.1.15.
  PowerVR is untested. Reports are welcome.

---

## 1. The game files

The app needs the **ExeFS** and **RomFS** of Resident Evil 6 (title ID `01002A000CD48000`), from a copy you own, in one of
two versions:

- **1.0.2** (recommended, the last update): the update's ExeFS, and the RomFS **with the update applied** (the base
  RomFS merged with the update's). It adds motion aiming and fixes some Chinese text.
- **1.0.0**: the base game's ExeFS and RomFS, no update.

How:

1. Use your own cartridge or eShop copy and your own Switch. **Don't download games or keys**; this project won't help
   with that.
2. Dump the base game (and the 1.0.2 update, for 1.0.2) on your Switch with a backup tool such as nxdumptool.
3. Dump that console's own `prod.keys` (e.g. Lockpick_RCM). They're for you only: never share them.
4. With those keys, extract the ExeFS and RomFS: "Dump ExeFS / RomFS" in an emulator you already use with your keys
   (with the update installed there, for 1.0.2), or `hactool` / `hactoolnet` (for 1.0.2, the update's NCA with the base
   NCA as its base).

Check your local laws on backups first. The result (any folder names):

```
RE6 game folder
├─ exefs   main, main.npdm, rtld, sdk, subsdk0
└─ romfs   nativeNXx64/ (arc, etc, movie, sa, sound, sound_dlc, system, update, serial.srt …)
```

The app checks `main`'s build ID (1.0.0 `2a797a895c35383b0c8052bc6e2b281b`, 1.0.2 `061d2a06cd700785e987c42ce2d72231`)
and `romfs/nativeNXx64/serial.srt`, and that the RomFS is the same version as the ExeFS (only 1.0.2's has
`nativeNXx64/etc/strap_BM_NOMIP.tex`). Other versions are refused.

## 2. Install and first start

1. Install the APK and copy the game folder to the phone, e.g. `Internal storage/RE6Port/game`. For 18 GB,
   `adb push exefs romfs /sdcard/RE6Port/game/` is much faster than MTP.
2. Open **RE6 port** and follow it:
   - **File access**: allow "access to all files". The game only reads the game folder and only writes the data folder.
   - **Game folder**: pick `RE6Port/game`; the app finds `exefs` and `romfs` and checks the version ("1.0.0" or "1.0.2").
   - **Data folder**: for saves, settings, shader caches and logs; a folder of its own is best, e.g. `RE6Port/data`.
   - **GPU driver**: keep "System driver", or "Add driver (.zip)" to import Turnip and select it. You can change it later
     in Settings → System → GPU driver; it applies at the next start.
3. On the first start the game shows its terms of use; accept them and it makes a save.

---

## Playing

### Touch controls

The default layout is made for RE6: the right thumb aims and shoots, the left stick floats (it appears where your thumb
lands), and dragging on an empty spot turns the camera. Once a controller is used the touch controls hide
themselves, and a touch on an empty spot brings them back; long-press an empty spot to hide or show them yourself.

| Button | What it does |
|---|---|
| ZL | Aim / cover. **Tap** to keep the gun up, tap again to lower it; **press and drag** to aim while holding |
| Crosshair button (left of ZL) | **Aim assist on / off** (lit when on) |
| ZR | Melee; fire while aiming. Press and drag to follow the target while firing |
| ZL+ZR (bolt) | Quick shot |
| Y / X | Reload, pick up / item slot |
| B / A | Solo action (dash, quick turn, dodge) / partner action |
| R / L | Herb tablet / route guide |
| D-pad | Up/down: items; left/right: weapons |
| R3 | Swap shoulders |
| − / + | Item menu / pause |

Every control can be moved, resized, hidden or given another icon or label in Settings → Controls → Edit layout, and you
can add buttons that press several at once.

### Settings

Tap the gear. Tabs along the top: **Controls**, **Graphics & Audio**, **Gameplay**, **Multiplayer**, **Mods & Cheats**,
**System**, **Credits & Licenses**. Most settings apply at once; those that need a restart say so. The main ones:

- **Graphics & Audio**: aspect ratio ("Fullscreen fit" fills a screen that isn't 16:9), base resolution (360p–1080p),
  frame-rate cap (up to 144), low-end mode, FPS counter, filters.
- **Gameplay**:
  - **Aim assist** (off / weak / medium / strong): raising the gun snaps the crosshair to the head of the nearest enemy
    you can see and follows it. The moment you move the right stick or swipe the screen, the aim is all yours until you
    raise the gun again. An enemy behind a wall, a door or another enemy isn't picked (if only part of it shows, that
    part is aimed at), and one lying on the floor only when nobody nearer is on their feet. Creatures with no head to
    hit are aimed at a body part taken from the game's own hit data. The strength sets the snap's reach (10° / 20° /
    35°) and how closely it follows.
  - **Motion sensor** (Aiming, off by default; 1.0.2): aim by turning and tilting the device. See
    [Motion aiming](#motion-aiming-102).
  - **Vibration** (off / weak / medium / strong, off by default): the game's own rumble, on the controller in use when
    it has motors (left and right apart) or on the device itself.
  - **Cheats**: unlimited ammo, rapid fire, one-hit kills, unlimited health, unlimited stamina, enemies can't grab,
    and a clock that doesn't run down in The Mercenaries and the other Extra Content modes (time bonuses still add;
    leave the stage from the pause menu). In local play the player who joins plays with the host's cheats and gets
    their own back on leaving. One-hit kills makes any real hit on an enemy lethal (not on you, your partner or other
    players), bosses too; one the story still needs alive is kept alive by the game itself.
  - Save export (Switch / Eden), backups and restoring one.
- **Controls**: layout, edit layout, aim sensitivity, floating stick, function icons, controller settings.
- **System**: GPU driver, menu language (English / 简体中文) and colours, performance and debug options.

### Motion aiming (1.0.2)

The 1.0.2 update aims by motion with Joy-Con; the port uses the device's own gyroscope for it:

1. Settings → **Gameplay** → **Aiming** → turn **Motion sensor** on, then restart the game. The game now sees player 1
   as a Joy-Con pair (it aims by motion only with Joy-Con), so some button prompts may show Joy-Con.
2. In the game's **OPTIONS**, set **MOTION CONTROLS** to ON.
3. In the same options, set the two motion **sensitivities** (horizontal and vertical). A save made with 1.0.0 has both
   at 0, and then nothing moves; the middle of the range is a good start.
4. Hold the device upright in front of you, raise the gun (ZL) and turn the device left and right, tilt it up and down.

With Motion sensor off the device reads as lying still and the controller is the handheld (or the Pro Controller in
docked mode), as before.

---

## Local multiplayer

Only local (same network) multiplayer for now; online play isn't done yet. The game's own "Local Communication" goes
over Wi-Fi: one device hosts, and another on the same network finds the room by itself, with no server and no IP to
type. Tested in the campaign (Y700 hosting, Odin 2 joining); the other modes haven't been tried.

1. Both devices on the **same Wi-Fi** (or one on the other's hotspot), **VPN off** on both.
2. On both, Settings → Multiplayer: keep "Find rooms on this Wi-Fi" on; leave "Match key" empty on both, or the same.
3. Host: start the campaign and choose **Local Communication** in Network Selection; wait on that screen.
4. The other: **Play Game → Friend Match**, and join the room when it shows up.

If the room isn't found:
- Some routers keep devices apart ("AP / client isolation"); try a phone hotspot.
- Or connect directly: on the host, see Settings → Multiplayer → "This device's address"; on the other, "Direct
  connection" → "Add a host to search" with that address.
- Ports: UDP 39511 for finding rooms, TCP / UDP 39510 for the room (changeable under "Direct connection").

The player who joins plays with the host's More enemies and cheats (a message says so, and they follow when the host
changes them); their own come back on leaving.

---

## FAQ

**It closes at start, or the picture is wrong?** Try the other driver (system ↔ Turnip). On the system driver keep
"extended dynamic state" and "dynamic vertex input" off.

**Black bars at the sides?** Graphics & Audio → Aspect ratio → Fullscreen fit, then restart the game.

**Low frame rate?** Lower the base resolution or turn on low-end mode, and check the frame-rate cap.

**"ExeFS not found" or wrong version?** Use the ExeFS of 1.0.0 or 1.0.2 (with `main` and `main.npdm`), and a RomFS of
the same version (1.0.2: with the update applied).

**Motion aiming does nothing?** It needs 1.0.2, Motion sensor on (and a restart), MOTION CONTROLS on and both motion
sensitivities above 0 in the game's options ([Motion aiming](#motion-aiming-102)).

**Limits for now**
- Saves made with 1.0.2 may not load in 1.0.0.
- Local multiplayer only.
- With fullscreen fit some 2D menu text is stretched sideways (about 11 % on a 16:10 screen).
- In-game web pages (e.g. the privacy policy) don't open and are skipped; friends and Nintendo Account are stubs.
- Your own mods, Lua scripts and cheat files (Mods & Cheats) haven't been tested much on this game. The release APK has
  no Lua runtime; build with `LUA_LAB=1` for it.

**Reporting a problem**: open an issue with your device, driver and relevant settings, and attach `log.txt` from the
data folder (and `crash.txt` if there is one).

### What's in the data folder

| File | What it is |
|---|---|
| `save/`, `save.bak/` | The save and its backup |
| `mhr.ini` | Your settings |
| `log.txt`, `crash.txt` | The last run's log (past 2 MB it keeps the first 512 KB and the last 1 MB), the last crash |
| `shaders/`, `pipelines*.bin`, `spirv.bin` | Shader caches: safe to delete, they're rebuilt |
| `mods/` | Mods and cheat files of your own |

The game files are only read, never changed.

---

## Building from source

You need the Android SDK (platform `android-33`, build-tools `35.0.0`), NDK `28.2.13676358`, JDK 17, Python 3 and `curl`:

```sh
bash tools/setup.sh         # third-party sources into third_party/
bash tools/shaders.sh       # the runtime's compute shaders
bash tools/build_ffmpeg.sh  # optional: FFmpeg's MP4 demuxer (a fallback for videos)
bash tools/build_apk.sh     # writes build/re6port.apk
```

`build_apk.sh` options (environment variables): `PACKAGE` / `LABEL` to install beside another build; `RELEASE=1` with
`KEYSTORE` / `KEY_ALIAS` for a signed release; `LUA_LAB=1` for the Lua runtime. The GitHub workflow
(`.github/workflows/build.yml`) runs the same steps.

On a device: `tools/re6_dev.sh build|install|run` builds a debuggable APK (`com.re6port.dev`), installs it, starts it and
pulls the log; `tools/lldb/` attaches a debugger to a crash that leaves no log. How the runtime works is in `docs/`
(written for the Monster Hunter Rise port; most of it applies).

---

## Legal, credits and license

**Legal**: an unofficial fan project, not affiliated with or endorsed by Capcom or Nintendo. Resident Evil, Biohazard and
Capcom are trademarks of Capcom Co., Ltd.; Nintendo Switch is a trademark of Nintendo. This repository contains no game
code, game data, keys or copyrighted assets from the game.

**Credits**
- [IamWilmar](https://github.com/IamWilmar): the original [mhrise-recomp](https://github.com/IamWilmar/mhrise-recomp).
- [klark231](https://github.com/klark231): the [mhrise-recomp fork](https://github.com/klark231/mhrise-recomp) this is
  based on: NVN to Vulkan, the SDK, the app, Local Play over IP and much more.
- [yun-wulian](https://github.com/yun-wulian): the Lua runtime, PC mod import, the Chinese menus and NVN / Vulkan fixes.
- gu-native by [khorne-hub](https://github.com/khorne-hub/gu-native) (Monster Hunter Generations Ultimate for Android):
  ideas such as the fullscreen fit. No gu-native code or artwork is included.
- Cheats: the weapon and grab cheats are the community's Atmosphere codes for this version (switch-cheats-db); health and
  stamina use the data locations from the codes by xtatu, ZiT866, gamerjin and Marloondx.
- The Eden emulator's shader recompiler, and the libraries in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
- The Resident Evil 6 port: MithrandirTheBrave (2026).

**License**: [GPL-3.0-or-later](LICENSE), like mhrise-recomp. The original repository's history isn't carried over;
this one starts from mhrise-recomp's code as of November 2026 with the Resident Evil 6 changes on top. Third-party
components keep their own licenses ([THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)).

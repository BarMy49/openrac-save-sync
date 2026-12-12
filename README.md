# Save Sync

[![build](https://github.com/BarMy49/openrac-save-sync/actions/workflows/build.yml/badge.svg)](https://github.com/BarMy49/openrac-save-sync/actions/workflows/build.yml)
[![release](https://img.shields.io/github/v/release/BarMy49/openrac-save-sync)](https://github.com/BarMy49/openrac-save-sync/releases/latest)
[![license](https://img.shields.io/github/license/BarMy49/openrac-save-sync)](LICENSE)

An [OpenRAC](https://github.com/OpenRAC/OpenRAC) mod that keeps your **Ratchet & Clank** saves on a
NAS or in a folder, so you can play on several devices (Windows, Linux, macOS, Android) and pick up
where you left off.

![The title screen asking whether to download the newer saves from the NAS](https://raw.githubusercontent.com/BarMy49/openrac-save-sync/main/docs/screenshots/title-prompt.jpg)

- **When the game saves** (the pause menu's Save, or an autosave), the memory card is uploaded.
- **When you quit**, anything not uploaded yet is uploaded.
- **At start**, the mod compares this device's card with the NAS copy. If the NAS copy is newer,
  the title screen asks in the game's own prompt box (above): Cross downloads, Triangle keeps this
  device's saves.
- **Save Sync** in the title's main menu (under Load Game) shows the status and lets you download,
  upload or check again by hand.

| The main menu | The Save Sync page |
|---|---|
| ![Save Sync in the title's main menu, under Load Game](https://raw.githubusercontent.com/BarMy49/openrac-save-sync/main/docs/screenshots/main-menu.jpg) | ![The Save Sync page: status, the NAS copy's time and device, and Download, Upload and Check again](https://raw.githubusercontent.com/BarMy49/openrac-save-sync/main/docs/screenshots/save-sync-page.jpg) |

PAL and NTSC-U discs. Needs OpenRAC's mod interface 1.11 or newer.

## Installing

In the OpenRAC launcher's **Mods** tab, choose **Add from a link** and paste
`https://github.com/BarMy49/openrac-save-sync`. The launcher downloads the build for your system from
the [latest release](https://github.com/BarMy49/openrac-save-sync/releases/latest) and checks it
against its `SHA256SUMS`. You can also download `save-sync-<version>.zip` from the release and use
**Add a mod**.

## Setting it up

In the launcher's Mods tab, under Save Sync's settings:

| Setting | |
|---|---|
| **NAS or folder** | `smb://nas/share/folder` to talk to the NAS directly (every system, Android included; no mounting needed), or a folder path such as `/Volumes/NAS/rac-saves`, `Z:\rac-saves` or `~/Dropbox/rac-saves`. The folder must already exist: an unmounted share is reported, never replaced by a new local folder |
| **SMB user / password / domain** | the NAS account. The password is stored **as plain text** in OpenRAC's mod list (`plugins.json`), so use a NAS account that can only reach the saves folder |
| **This device's name** | shown beside the NAS copy ("from steamdeck") |
| **At start** | *Ask when the NAS is newer* (default), *Download newer without asking*, or *Do not check* |
| **Upload when the game saves / when quitting** | both on by default |
| **Backups kept** | 10 by default, on each side |

## When it asks, and when it doesn't

The mod remembers the card as it was at the last sync. At start:

| This device | NAS | What happens |
|---|---|---|
| same as the NAS | | nothing |
| no saves at all | has saves | downloaded at once, before the game reads its card (nothing to lose) |
| unchanged since the last sync | changed | **asks** (or downloads, with *Download newer without asking*) |
| changed since the last sync | unchanged | uploads (a quit that could not reach the NAS) |
| changed | changed | **asks** which to keep, whatever the setting |
| has saves | nothing yet | uploads |

If you start a game before answering (or before the NAS answered), the card isn't touched while
the game is running. A message tells you to use Save Sync on the title screen next time.

## Safety

- **Nothing is overwritten without a copy.** Before a download, this device's card is copied to
  Save Sync's mod files (`mod-data/save-sync/backups/<time>/`, beside OpenRAC's memory cards; on
  Android, Files → OpenRAC → Mod files). Before an upload, the NAS copy is moved to
  `<card>.backups/<time>/` on the NAS.
- **Uploads are all or nothing.** The card is first written whole to `<card>.incoming/` on the
  NAS and only then renamed into place, so a dropped connection leaves the previous copy as it was.
- **Downloads are checked first.** Every `save<N>.bin` must pass the SDK's Ratchet & Clank save
  check (or be an empty slot). Each file is written beside the old one and then renamed over it.
- The port's own temporary files and its `.backup_*` folders are never synced. A co-op party's
  saves (`<card>-coop`) never reach your own card, so they are never uploaded either.
- All file and network work runs on a thread of its own, so a slow or sleeping NAS doesn't stall
  the game. At quit, the mod waits at most 20 seconds for the NAS.

On the NAS the layout, under the folder you named, is:

```
SCES_509.16/              the card (SCUS_971.99 for NTSC-U)
SCES_509.16.info          when, from which device, and its digest
SCES_509.16.backups/      the copies uploads replaced
```

## Building

```sh
python3 tools/fetch_sdk.py          # the SDK sdk.lock pins (1.42.0), into .sdk/
cmake -S . -B build -G Ninja
cmake --build build && ctest --test-dir build
python3 .sdk/openrac-mod-sdk-*/tools/package_mod.py build/package/save_sync
```

CMake downloads [libsmb2](https://github.com/sahlberg/libsmb2) at a pinned commit and builds it into
the mod. Pass `-DSAVE_SYNC_LIBSMB2_DIR=<checkout>` to build offline. Pushing a tag `v0.1.0` makes the
workflow build Windows, Linux, macOS and Android and publish the release that the launcher installs from.

Code: `src/sync_core.*` is the sync with no game in it (tested by `tests/sync_core_test.cpp`),
`src/folder_store.cpp` and `src/smb_store.cpp` are the two kinds of remote, and `src/save_sync.cpp`
is the mod (hooks, worker thread, title-screen page).

## Licence

GPL-3.0-or-later ([LICENSE](LICENSE)). libsmb2 is LGPL-2.1-or-later; its licence ships beside the
mod as `LICENSE.libsmb2-LGPL-2.1.txt`.

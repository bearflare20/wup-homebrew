> [!NOTE]
> This is a fork from [ravensclawx/wup-homebrew](https://github.com/ravensclawx/wup-homebrew). If you want stability, you should use their repository instead.
> Code was written with the use of artificial intelligence.
> Support won't be provided.
# wup-homebrew

Custom firmware for the **Wii U GamePad** (model WUP-010), side by side with Nintendo's. Hold **A** at power-on and
the GamePad starts **wup-homebrew**: our own kernel, the **Homebrew Menu** and its apps, with the whole pad to
themselves. Without A, Nintendo's firmware starts normally.

**Autoboot is disabled** to avoid interfering with console wake and standby. This version ignores any previous
Autoboot setting. Settings > System shows the boot instructions instead of a toggle.

**Website: [ravensclawx.github.io/wup-homebrew](https://ravensclawx.github.io/wup-homebrew/)**: installing, apps, PC games and help.

<p align="center"><img src="menu/docs/images/home.png" width="427" alt="The Homebrew Menu"> <img src="menu/docs/images/settings.png" width="427" alt="Settings"></p>

**To start Homebrew without asking the Wii U to turn on**, hold **A** and press **TV** on the sleeping GamePad
instead of Power. To shut down, hold Power until the screen fades,
then release it. The pad waits for you to let go before entering standby.

**Console wake (experimental):** after Homebrew shuts down, Nintendo's firmware handles wireless standby setup.
When the console wakes the GamePad, leave A released to use Nintendo's firmware.
This needs the new early hook **and** kernel: install both with the installer built from this version, not just
Software Update. The handoff has been tested in the emulator; wireless wake still needs a paired hardware test.

## How it works

```
 power on ─▶ boot ROM ─▶ stage 2 (Nintendo's, untouched) ─▶ Nintendo's firmware, its first instruction
                                                                │  a 4-byte branch to
                                                                ▼
                                          the early hook (~1 KB): Normal or TV start with A held?
                                    no │                                              │ yes
                                       ▼                                              ▼
                     Nintendo's firmware, exactly as before        the wup-homebrew kernel (its drivers: screen,
                     (pairing, the Wii U, TV remote, standby)      sound, buttons, flash, Wi-Fi, mic, rumble)
                                                                    └─ the Homebrew Menu ─▶ apps (one flat 1.8 MB
                                                                       block each; nothing of Nintendo's runs)
```

- **Stock stays stock.** The hook replaces the entry branch and two regions of NFC data. On the stock path it restores
  the original bytes in RAM before Nintendo's firmware runs from its normal start.
- **The whole pad.** Under wup-homebrew nothing of Nintendo's runs: apps get the CPU and about 1.8 MB of memory each,
  where they had a few hundred KB around Nintendo's firmware.
- **Safe.** If the kernel or the menu in flash is not whole, A starts stock. Hold Power for a second and release
  it to turn the pad off.

## Get it

From a Wii U with [Aroma](https://aroma.foryour.cafe/): the **Homebrew Menu Installer** (`homebrew_menu_installer.wuhb`
from the [fork's releases](https://github.com/bearflare20/wup-homebrew/releases)), which installs through the GamePad's own
firmware update: no opening the pad. Steps: [installer](installer#use). **Had version 1?** Remove it
with the version 1 installer first, then install version 2.

After that, **Settings > System > Software Update** lets you install the **Latest Release** or opt in to a
**Pre-release** from the fork. Choose **Latest Release** again to return to stable. If your installed menu still
checks the upstream repository, install a build that includes the fork's update feed. You can use the Wii U
installer, UART, or Wi-Fi on a pad running the Homebrew Menu ([menu/docs/install.md](menu/docs/install.md)).

### Something wrong?

- **Quick Start says "preparing", or the GamePad's own screens look wrong** after using 2.2.0 or older: on some
  GamePads those versions kept apps where the GamePad's own language data is stored. Update to 2.2.1 or later: it
  moves your apps to a safe place (it tells you once). Then, on the Wii U, change the language in System Settings and
  change it back, which writes the GamePad's language data again.
- **Black screen with sound**, **red screen**, or **an empty Wi-Fi list** on 2.x: fixed in 2.2.1. Update with the
  installer on the Wii U, since Software Update needs a working screen.
- Still stuck? [Open an issue](https://github.com/ravensclawx/wup-homebrew/issues) with your GamePad's region and,
  if you can, a photo of the screen. A red screen is a crash we can trace.

## What's here

| Folder | What |
|---|---|
| [`kernel`](kernel) | the wup-homebrew kernel: scheduler, the pad's drivers (NFC among them), the services apps use |
| [`libwup`](libwup) | the SDK: the runtime every app is built on (C library, LVGL, threads, sockets, the pad's hardware), the `.wup` app format, and the tools to build, send and debug apps |
| [`menu`](menu) | the early hook, the Homebrew Menu (with its App Store and Software Update), and the install tools (UART, Wi-Fi) |
| [`installer`](installer) | the Homebrew Menu Installer: a Wii U app that installs through the GamePad's own firmware update |
| [`libwupstream`](libwupstream) | the library for computer programs that use the GamePad through the menu's Stream |
| [`wup-emu`](emulator) | the GamePad emulator, running the real boot ROM and flash of your own pad |
| [`website`](website) | the website: plain HTML, published on GitHub Pages |

Why it is one repository, which folder to change, and how to make an app in its own: [CONTRIBUTING.md](CONTRIBUTING.md).

## Apps

Apps come to the GamePad through the App Store, from any repositories you add, or over File Sharing (FTP):

- [RetroArch](https://github.com/ravensclawx/wup-retroarch): RetroArch 1.19.1 with its menu, and its cores loaded as
  it runs: Gambatte (Game Boy, Game Boy Color) and QuickNES (NES).
- [Doom](https://github.com/ravensclawx/wup-doom): the shareware episode, with the original OPL music.
- [Moonlight](https://github.com/ravensclawx/wup-moonlight): play your computer's games on the GamePad, streamed by
  [Sunshine for the Wii U GamePad](https://github.com/ravensclawx/sunshine-gamepad) (Windows and Linux).

**Stream** (press **-**): programs on your computer use the GamePad as their screen and controller, with nothing to install
on it. [Cemu](https://github.com/ravensclawx/cemu-gamepad), [melonDS](https://github.com/ravensclawx/melonds-gamepad) and
[Azahar](https://github.com/ravensclawx/azahar-gamepad) for Windows and Linux do, as the Wii U's own GamePad or the DS's and the
3DS's touch screen; Cemu and Azahar take amiibo from its NFC touchpoint. Your own programs can too:
[libwupstream](libwupstream).

Write your own with [libwup](libwup): `kit = yes` in an app's `app.cfg` gives it the menu's look.

## Quick start

Needs LLVM (`clang`, `ld.lld`), Python 3 with Pillow, meson and ninja.

```
make -C kernel                                              # the kernel -> kernel/build/kernel.bin
cd libwup && python3 tools/wupbuild.py examples/hello      # an app -> build/apps/hello_world.wup
python3 tools/wuplink.py build/apps/hello_world.wup         # send it to the pad (press Y in the Homebrew Menu first)
cd ../menu && python3 ../libwup/tools/wupbuild.py app  # the menu itself
python3 tools/mkflash.py DUMP.bin build/emu.bin             # wup-homebrew in a copy of your pad's flash: try it in wup-emu
```

## Notes

- Only GamePad firmware LVC rev 7677 (`NR4_12_20140805_release`, Nintendo's last) is supported.
- No Nintendo code or firmware is included. At start-up the kernel reads two things from the pad's own firmware
  bank: the Wi-Fi radio's firmware (Broadcom's, which runs inside the radio chip) and the settings of its board. The
  display and sound start-up replays the register values the stock firmware writes (`kernel/src/fw_init.c`,
  `fw_audio.c`, recorded in the emulator). The emulator and the install tools need dumps of your own pad, kept outside
  the repository (`wup-firmware/` next to these folders is ignored, or `WUP_FIRMWARE=path`).

## Licence

**GPL-3.0-or-later** ([LICENSE](LICENSE)): the kernel, libwup, menu and wup-emu. Apps built with libwup are
therefore GPL too. `installer` is GPL-2.0-or-later, like DRXUtil, which it is built on.

Third-party code is fetched by the builds, not kept here, each under its own licence (`libwup/tools/deps.py`):
BearSSL, jsmn and picohttpparser (MIT), LVGL (MIT), littlefs (BSD-3-Clause), lwIP (BSD-3-Clause), picolibc (BSD),
tinf (zlib). Kept here with their own licences: the Inter fonts (SIL OFL 1.1), Hello World's icon (Twemoji,
CC-BY 4.0); App Store's and Software Update's icons are drawn with Font Awesome Free symbols (CC-BY 4.0,
fontawesome.com).

# Contributing

## Making an app? You don't need this repository's internals

Apps live in their own repositories and build against [libwup](libwup). Start from
[`libwup/examples/hello`](libwup/examples/hello) and [writing apps](libwup/docs/apps.md); the published apps are
complete examples:
[RetroArch](https://github.com/ravensclawx/wup-retroarch) and [DOOM](https://github.com/ravensclawx/wup-doom).

```
git clone https://github.com/ravensclawx/wup-homebrew
git clone https://github.com/you/your-app             # next to it, with an app.cfg
cd wup-homebrew/libwup && python3 tools/wupbuild.py ../../your-app
python3 tools/wuplink.py ../../your-app/build/apps/your_app.wup     # press Y in the Homebrew Menu first
```

To get it into the App Store, host your own repository (`menu/tools/mkrepo.py` makes one; people add it with
Y, Repositories, in the App Store) or open a pull request on
[wup-homebrew-apps](https://github.com/ravensclawx/wup-homebrew-apps).

## Why one repository

The kernel, libwup, the menu and the installer work only as a set. libwup calls the kernel through a fixed table
(`libwup/include/wupk.h`), the menu is a libwup app, and the installer carries that exact kernel and menu. Nothing
checks versions between them, so a mismatch doesn't give an error: it breaks pads. Most fixes touch several of
them at once (2.2.1's did: kernel, libwup, menu and installer). Here that is one commit, and one tag is one set
known to work together.

## Where things are

| Change | Folder | Build | Try it |
|---|---|---|---|
| A driver, the scheduler, what apps can call | `kernel/` | `make -C kernel` | wup-emu, then a pad |
| The SDK: C library glue, LVGL, sockets, storage | `libwup/` | `python3 tools/wupbuild.py examples/hello` (in `libwup/`) | `tools/wuplink.py` to a pad |
| The Homebrew Menu, App Store, Software Update | `menu/app/`, `menu/common/` | `python3 ../libwup/tools/wupbuild.py app` (in `menu/`) | `tools/mkflash.py` + wup-emu, or `tools/install.py` over Wi-Fi |
| What runs at power-on (the early hook) | `menu/boot/` | `menu/tools/mkflash.py` builds it | wup-emu only, then UART |
| The Wii U installer | `installer/` | `python3 build.py` (Docker) | `test/test_fwpatch.py`, then wup-emu |
| Streaming from a computer | `menu/stream/` (the GamePad's side, in the menu), `libwupstream/` (the computer's) | with the menu; `sh build.sh` (in `libwupstream/`) | `libwupstream/tools/standin.py`, then a pad |
| The emulator | `emulator/` | `make` | itself |
| The website | `website/` | nothing to build | open `index.html`; published from the `gh-pages` branch: `git subtree push --prefix website origin gh-pages` |

Needs: LLVM (`clang`, `ld.lld`), Python 3 with Pillow, meson and ninja. The emulator needs SDL2 and dumps of your
own GamePad (`wup-firmware/` next to these folders; never committed).

## Testing

- **wup-emu runs the real firmware, but it isn't the real GamePad.** It answers every chip at once and accepts
  things the hardware rejects. Anything that talks to a chip (I2C, SPI, the power chip) has to match the stock
  firmware's own bytes, transaction split and timing, which you can trace in the emulator (`I2C_LOG=1`, `UIC_LOG=1`).
  Then try it on a real pad before a pull request.
- Keep a way back when testing on a pad: a UART connection ([wiring](menu/docs/wiring.md)), or install from
  the Wii U, which can always restore stock.

## Drafting a release

Set both `version` and `MENU_VERSION` in [menu/app/app.cfg](menu/app/app.cfg) to the new version and push
the commit. In **Actions → Draft release → Run workflow**, select the branch to build. The workflow uses
`MENU_VERSION` for the tag (for example, `v2.10.2`) and attaches `homebrew_menu_installer.wuhb` and
`wup-homebrew-update.zip` from the same commit. Review the generated notes and publish manually from Releases.

## Pull requests

- One change per pull request, and say what you tested it on (wup-emu, or a GamePad and its region).
- GPL-3.0-or-later (`installer/`: GPL-2.0-or-later).
- Bugs: [open an issue](https://github.com/ravensclawx/wup-homebrew/issues) with your GamePad's region and, for a
  crash, a photo of the screen.

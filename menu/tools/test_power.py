"""Exercise the real ARM hook in wup-emu without any Nintendo files.
Build emulator, kernel and menu first; run python3 menu/tools/test_power.py.
"""
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import zlib

import mkflash
import paths

ROOT = Path(__file__).resolve().parents[2]
EMU = ROOT / 'emulator' / 'wup-emu'


def test_power():
    # Stand in for stage 2: the relocated hook only needs the two pieces at
    # the correct spacing. Loop at stock's second instruction or kernel entry.
    near, far = mkflash.build_early()
    # Copy the ROM page to underlying RAM, then unmap ROM and reset. The
    # kernel needs writable vectors and its service table at address 0x80.
    with tempfile.TemporaryDirectory() as tmp:
        subprocess.run(['clang', '-target', 'armv5te-none-eabi', '-x', 'assembler', '-c', '-',
                        '-o', 'stub.o'], cwd=tmp, check=True, text=True, input="""
            .arm
            mov r0, #0
            mov r1, #4096
        1:  ldr r2, [r0]
            str r2, [r0], #4
            cmp r0, r1
            blo 1b
            mov r0, #0
            ldr r1, =0xea00003e   @ b 0x100 from address 0
            str r1, [r0]
            mov r0, #1
            ldr r1, =0xf0004424   @ select SPI flash
            str r0, [r1]
            mov r1, #0xf0000000
            str r0, [r1, #4]      @ reset into RAM
            .ltorg
        """)
        subprocess.run([paths.OBJCOPY, '-O', 'binary', 'stub.o', 'stub'], cwd=tmp, check=True)
        rom = bytearray((Path(tmp) / 'stub').read_bytes().ljust(4096, b'\0'))
    rom[0x44:0x48] = mkflash.arm_b(0x44, 0x44)
    rom[0x100:0x100+len(near)] = near
    offset = 0x100 + mkflash.EARLY2_ADDR - mkflash.EARLY_ADDR
    rom[offset:offset+len(far)] = far

    flash = bytearray(0x800000)
    original = b'X' * mkflash.NFC_SIZE
    struct.pack_into('<I', flash, mkflash.BANK1 + mkflash.NFC_OFF, zlib.crc32(original))
    start = mkflash.BANK1 + mkflash.NFC_OFF + 4
    flash[start:start+len(original)] = original
    struct.pack_into('<4sI', flash, mkflash.KMENU_HDR, b'WMNU', 64)
    image = mkflash.arm_b(0, 0) + bytes(252)
    struct.pack_into('<4sII', flash, mkflash.SYS_HDR, b'GPST', len(image), zlib.crc32(image))
    flash[mkflash.SYS_IMG:mkflash.SYS_IMG+len(image)] = image

    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp)
        (path / 'rom').write_bytes(rom)

        def run(mode, button, legacy_autoboot, shutdown=None, press_ms=0):
            cfg = bytes([1, legacy_autoboot]) + bytes(73) + bytes([4])
            struct.pack_into('<4s4I76s', flash, 0xb0000, b'WCFG', 1, 1, 76, zlib.crc32(cfg), cfg)
            (path / 'flash').write_bytes(flash)
            cmd = [EMU, '--bootrom', 'rom', '--flash', 'flash', '--headless', '--cycles',
                   '400000000' if shutdown else '6000000']
            if button:
                cmd += ['--hold', button, str(press_ms), '100']
            if shutdown:
                cmd += ['--flash-writeback', '--hold', 'power', '1000', '5000' if shutdown == 'held' else '3000']
            env = dict(os.environ, UIC_BOOTPARAM=str(mode), UIC_EEPROM='eeprom', RAMDUMP='ram', UART_LOG='1')
            result = subprocess.run(cmd, env=env, cwd=tmp, capture_output=True, timeout=30, check=True)
            log = result.stderr.decode(errors='replace')
            if shutdown:
                assert 'apps: running Homebrew Menu' in log, log
                # Old hooks still read the newest record after a menu-only update.
                expected = cfg[:1] + b'\0' + cfg[2:]
                record = (path / 'flash').read_bytes()[0xb1000:0xb1060]
                assert record == struct.pack('<4s4I76s', b'WCFG', 1, 2, 76, zlib.crc32(expected), expected)
                assert 'power off: LCD power off' in log, log
            if shutdown == 'held':
                assert 'GamePad powered off' not in log and 'rebooting SoC' not in log, log
                return 'waiting'
            if shutdown == 'legacy':
                assert 'GamePad powered off' in log and 'rebooting SoC' not in log, log
                return 'off'
            if 'pc=00000044' in log:
                assert 'r0=000000df' in log
                assert (path / 'ram').read_bytes()[mkflash.EARLY_ADDR:mkflash.EARLY_ADDR+len(original)] == original
                if shutdown:
                    assert log.count('rebooting SoC into mode 11') == 1, log
                return 'stock'
            assert 'pc=00010000' in log and 'r0=4c574f57' in log, log
            return 'menu'

        for saved in (False, True):
            for button in ('power', 'home', None):
                assert run(0, button, saved) == 'stock'
            assert run(9, None, saved) == 'stock'
            assert run(0, 'a', saved) == 'menu'
            assert run(9, 'a', saved) == 'menu'
        assert run(0, 'a', False, press_ms=5) == 'menu'
        for mode in (2, 5, 6, 11, 12, 14, 255):
            assert run(mode, 'a', True) == 'stock'
        flash[mkflash.SYS_IMG] ^= 1
        assert run(9, 'a', True) == 'stock'

        # Run the actual kernel, hold Power, and check that even with a legacy Autoboot flag
        # and A (replayed by the emulator on restart) we return to stock.
        menu = mkflash.menu_slot(Path(mkflash.MENU).read_bytes())
        flash[mkflash.KMENU_HDR:mkflash.KMENU_HDR+len(menu)] = menu
        kernel = mkflash.kernel_slot(Path(mkflash.KERNEL).read_bytes())
        flash[mkflash.SYS_HDR:mkflash.SYS_HDR+len(kernel)] = kernel
        assert run(0, 'a', True, shutdown='held') == 'waiting'
        assert run(9, 'a', True, shutdown='wowl') == 'stock'

        # Simulate a kernel-only update under the old hook's handoff value.
        assert rom.count(b'WOWL') == 1
        (path / 'rom').write_bytes(rom.replace(b'WOWL', b'HOOK'))
        assert run(0, 'a', True, shutdown='legacy') == 'off'


if __name__ == '__main__':
    test_power()
    print('Power tests passed')

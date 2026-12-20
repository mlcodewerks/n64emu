"""Run synthetic Aleck64 and iQue programs through a built libretro core."""

import argparse
import ctypes as c
import hashlib
import io
import os
import struct
import tempfile
import zipfile
import zlib
from pathlib import Path


class Game(c.Structure):
    _fields_ = [("path", c.c_char_p), ("data", c.c_void_p),
                ("size", c.c_size_t), ("meta", c.c_char_p)]


class Variable(c.Structure):
    _fields_ = [("key", c.c_char_p), ("value", c.c_char_p)]


class Descriptor(c.Structure):
    _fields_ = [("port", c.c_uint), ("device", c.c_uint), ("index", c.c_uint),
                ("id", c.c_uint), ("description", c.c_char_p)]


class ContentOverride(c.Structure):
    _fields_ = [("extensions", c.c_char_p), ("need_fullpath", c.c_bool),
                ("persistent_data", c.c_bool)]


def words(*values):
    return struct.pack(f">{len(values)}I", *values)


def ique_image():
    image = bytearray(0x100000)
    image[:16] = words(0x80371240, 0x0F, 0x80000400, 0x144C)
    boot = words(
        0x3C08A440, 0x3409020C, 0xAD090018,  # Start the VI field clock.
        0x3C08A430, 0x3C090002, 0x35292000, 0xAD09003C,  # Enable BB IDE and flash mask bits.
        0x8D0A003C, 0x2402000E, 0x8D0D0014, 0x3C0BA000,  # Trigger the keepalive call.
        0xAD6A0600, 0xAD620604, 0x8D6C035C, 0x918D0000,
        0xAD6D0608, 0x240D005A, 0xA18D0000, 0x1000FFFF, 0,
    )
    image[0x1000:0x1000 + len(boot)] = boot
    return bytes(image)


def with_crc(image, expected):
    """Set the fixture's final word to match the ROM-set metadata."""
    prefix = zlib.crc32(memoryview(image)[:-4])
    baseline = zlib.crc32(bytes(4), prefix)
    basis = {}
    for bit in range(32):
        mask = 1 << bit
        delta = zlib.crc32(mask.to_bytes(4, "little"), prefix) ^ baseline
        while delta:
            lead = delta.bit_length()
            if lead not in basis:
                basis[lead] = (delta, mask)
                break
            column, solution = basis[lead]
            delta ^= column
            mask ^= solution
    delta, suffix = expected ^ baseline, 0
    while delta:
        column, solution = basis[delta.bit_length()]
        delta ^= column
        suffix ^= solution
    image[-4:] = suffix.to_bytes(4, "little")
    assert zlib.crc32(image) == expected
    return image


def aleck_image(e90=False, *, size=None, header_crc=None, chip_crc=None, vi_width=320, execute_sdram=False):
    image = bytearray(size or (0x1000000 if e90 else 0x800000))
    image[:16] = words(0x80371240, 0x0F, 0x80000400, 0x144C)
    if header_crc:
        image[0x10:0x18] = words(*header_crc)
    image[0x3B:0x3F] = b"ZHAJ"
    program = [
        0x3C08A440, 0x3409020C, 0xAD090018,  # Start the VI field clock.
        0x34090002, 0xAD090000, 0x34091000, 0xAD090004,
        0x34090000 | vi_width, 0xAD090008, 0x3C09006C, 0x352902EC, 0xAD090024,
        0x3C090025, 0x352901FF, 0xAD090028, 0x34090200, 0xAD090030,
        0x34090400, 0xAD090034,
        0x3C080040, 0x40885000, 0x40802800, 0x40800000,  # EntryHi=00400000, 4 KiB pages, index 0.
        0x3C080300, 0x35080017, 0x40881000, 0x3C080302,
        0x35080017, 0x40881800, 0x42000002, 0,          # Map C0000000 SDRAM and C0800000 I/O.
    ]
    video = (0xD0000000, 0xD0010000, 0xD0030000) if e90 else (0xD0800000, 0xD0801000, 0xD0802000)
    for index, (even, odd) in enumerate((video[:2], (video[2], 0), (0xC0400000, 0)), 1):
        program.extend((0x3C080040, 0x35080000 | index * 0x2000, 0x40885000,
                        0x34080000 | index, 0x40880000))
        for address, target in ((even, 0x40881000), (odd, 0x40881800)):
            entry = (address >> 6) | 0x17 if address else 0
            program.extend((0x3C080000 | (entry >> 16), 0x35080000 | (entry & 0xFFFF), target))
        program.extend((0x42000002, 0))
    program.extend((
        0x3C080040, 0x3C0BA000,
        0x950A4000, 0xAD6A060C,  # Disabled status halfword.
        0x3C090064, 0x35290014, 0xAD092004,  # Tile at x=100, y=20.
        0x34090020, 0xAD092008, 0x3C090064, 0x35290024, 0xAD09200C,  # Empty cell below it.
        0x3C09001F, 0x3529001F,
        *(0xAD093000 | offset for offset in range(0, 20, 4)),  # Red palette entries 0-9.
        0x34091084, 0xAD093018, 0x3C092108, 0x35294210, 0xAD09301C,  # Separator greys.
        0x34090001, 0xA509401E,  # Enable the overlay by writing the low halfword.
        0x950A4000, 0xAD6A0610,  # Enabled status halfword.
        0x34091234, 0xAD090000, 0x8D0A0000, 0xAD6A0600,
        0x34095678, 0xAD096000, 0x8D0A6000, 0xAD6A0608,  # The second SDRAM bank.
        0x34090100, 0xAD091008,  # Select the first Mahjong matrix row.
        0x3C09B100, 0x8D2A0000, 0xAD6A061C,  # First word of the second program chip, if present.
    ))
    if execute_sdram:
        program.extend((
            0x34090004, 0x40890000, 0x3C09007F, 0x3529E000, 0x40892800,  # Index 4, two 4 MiB pages.
            0x3C090100, 0x40895000, 0x3C090300, 0x35290017, 0x40891000,
            0x3C090301, 0x35290017, 0x40891800, 0x42000002, 0,
            0x3C0C0140, 0x358C0010,  # Execute a subroutine from the upper SDRAM bank.
            0x3C09240A, 0x35294567, 0xAD890000,  # addiu t2, zero, $4567
            0x3C0903E0, 0x35290008, 0xAD890004, 0xAD800008,  # jr ra; nop
            0x0180F809, 0, 0xAD6A0620,
        ))
    poll = (0x8D0A1004, 0xAD6A0604, 0x8D0A1000, 0xAD6A0614, 0x8D0A1008, 0xAD6A0618)
    program.extend((*poll, 0x10000000 | ((-len(poll) - 1) & 0xFFFF), 0))
    boot = words(*program)
    image[0x40:0x40 + len(boot)] = boot
    image[0::2], image[1::2] = image[1::2], image[0::2]
    if chip_crc is None and header_crc is None:
        chip_crc = 0xC9DE64DB if e90 else 0x02FAA8A7
    return bytes(with_crc(image, chip_crc) if chip_crc is not None else image)


def encrypted_app():
    # The checked-in ciphertext is the synthetic program encrypted independently
    # with these fixture keys and IVs and four zero padding bytes.
    image = ique_image()[:0x107C]
    common_key, title_key = bytes(range(16)), bytes(range(16, 32))
    title_iv, content_iv = bytes(range(32, 48)), bytes(range(48, 64))
    app = (Path(__file__).resolve().parent / "fixtures/ique_synthetic_app.bin").read_bytes()

    cmd = bytearray(0x29AC)
    cmd[:8] = words(0x807D0000, 0x800)
    cmd[0x280C:0x2810] = words(len(image))
    cmd[0x2814:0x2824] = title_iv
    cmd[0x2824:0x2838] = hashlib.sha1(image).digest()
    cmd[0x2838:0x2848] = content_iv
    cmd[0x2898:0x289C] = words(0xABCDE)
    cmd[0x289C:0x28AC] = bytes.fromhex("9bb5f601884fcd6f6e29b23f82cca77a")
    return image, bytes(cmd), app, common_key, title_key


def archive(*entries):
    buffer = io.BytesIO()
    with zipfile.ZipFile(buffer, "w", zipfile.ZIP_DEFLATED) as file:
        for name, data in entries:
            file.writestr(name, data)
    return buffer.getvalue()


def verify(path):
    core = c.CDLL(str(path.resolve()))
    callbacks = []

    def callback(name, result, *params):
        def register(function):
            callback_type = c.CFUNCTYPE(result, *params)
            register_callback = getattr(core, f"retro_set_{name}")
            register_callback.argtypes = (callback_type,)
            register_callback.restype = None
            callbacks.append(callback_type(function))
            register_callback(callbacks[-1])
            return function
        return register

    held = 0
    keyboard = set()
    options = {b"n64emu_disable_expansion_pak": b"enabled"}
    options_updated = False
    buttons = {}
    path_extensions = set()
    last_frame = None
    system_directory = None
    files = {}
    vfs = (c.c_void_p * 9)()

    def file_callback(index, result, *params):
        def register(function):
            callbacks.append(c.CFUNCTYPE(result, *params)(function))
            vfs[index] = c.cast(callbacks[-1], c.c_void_p)
            return function
        return register

    @file_callback(1, c.c_void_p, c.c_char_p, c.c_uint, c.c_uint)
    def open_file(path, access, hints):
        if access != 1:
            return None
        try:
            stream = open(os.fsdecode(path), "rb")
        except OSError:
            return None
        files[id(stream)] = stream
        return id(stream)

    @file_callback(2, c.c_int, c.c_void_p)
    def close_file(handle):
        files.pop(handle).close()
        return 0

    file_callback(3, c.c_int64, c.c_void_p)(lambda handle: os.fstat(files[handle].fileno()).st_size)
    file_callback(4, c.c_int64, c.c_void_p)(lambda handle: files[handle].tell())
    file_callback(5, c.c_int64, c.c_void_p, c.c_int64, c.c_int)(
        lambda handle, offset, origin: files[handle].seek(offset, origin))

    @file_callback(6, c.c_int64, c.c_void_p, c.c_void_p, c.c_uint64)
    def read_file(handle, out, size):
        data = files[handle].read(size)
        c.memmove(out, data, len(data))
        return len(data)

    file_callback(7, c.c_int64, c.c_void_p, c.c_void_p, c.c_uint64)(lambda *_: -1)
    file_callback(8, c.c_int, c.c_void_p)(lambda *_: 0)

    class VfsInfo(c.Structure):
        _fields_ = [("version", c.c_uint32), ("iface", c.c_void_p)]

    @callback("environment", c.c_bool, c.c_uint, c.c_void_p)
    def environment(command, data):
        nonlocal options_updated
        if command == 65:
            override = c.cast(data, c.POINTER(ContentOverride))
            i = 0
            while override[i].extensions:
                if override[i].need_fullpath:
                    path_extensions.update(override[i].extensions.split(b"|"))
                i += 1
            return True
        if command == 45 | 0x10000:
            VfsInfo.from_address(data).iface = c.addressof(vfs)
            return True
        if command == 9 and system_directory:
            c.c_char_p.from_address(data).value = system_directory
            return True
        if command == 15:
            option = Variable.from_address(data)
            if option.key in options:
                option.value = options[option.key]
                return True
        if command == 17:
            c.c_bool.from_address(data).value = options_updated
            options_updated = False
            return True
        if command == 11:
            desc = c.cast(data, c.POINTER(Descriptor))
            buttons.clear()
            index = 0
            while desc[index].description:
                entry = desc[index]
                if entry.device == 1:
                    buttons[entry.port, entry.id] = entry.description
                index += 1
            return True
        return command in (10, 51 | 0x10000)

    @callback("input_state", c.c_int16, c.c_uint, c.c_uint, c.c_uint, c.c_uint)
    def input_state(port, device, index, button):
        if port == 0 and device == 3:
            return button in keyboard
        return held if port == 0 and device == 1 and button == 256 else 0

    callback("input_poll", None)(lambda: None)
    @callback("video_refresh", None, c.c_void_p, c.c_uint, c.c_uint, c.c_size_t)
    def video_refresh(pixels, width, height, pitch):
        nonlocal last_frame
        if pixels:
            last_frame = (c.string_at(pixels, height * pitch), width, pitch)

    callback("audio_sample_batch", c.c_size_t, c.c_void_p, c.c_size_t)(lambda _, count: count)
    core.retro_load_game.argtypes = (c.POINTER(Game),)
    core.retro_load_game.restype = c.c_bool
    core.retro_get_memory_data.argtypes = (c.c_uint,)
    core.retro_get_memory_data.restype = c.c_void_p
    core.retro_get_memory_size.argtypes = (c.c_uint,)
    core.retro_get_memory_size.restype = c.c_size_t
    core.retro_serialize_size.restype = c.c_size_t
    for name in ("retro_serialize", "retro_unserialize"):
        function = getattr(core, name)
        function.argtypes = (c.c_void_p, c.c_size_t)
        function.restype = c.c_bool

    def load(name, data=None):
        content = c.create_string_buffer(data) if data is not None else None
        game = Game(str(name).encode(), c.addressof(content) if content else None,
                    len(data) if data is not None else 0, None)
        return core.retro_load_game(c.byref(game))

    def read(offset):
        return c.c_uint32.from_address(core.retro_get_memory_data(2) + offset).value

    arcade = aleck_image()
    core.retro_init()
    try:
        assert {b"zip", b"7z", b"cmd"} <= path_extensions
        assert not load("invalid.zip", b"PK\x03\x04broken")
        assert not load("invalid.7z", b"7z\xbc\xaf\x27\x1cbroken")
        assert not load("encrypted.app", bytes(0x2000))
        e90 = aleck_image(e90=True, chip_crc=0xC9DE64DB, vi_width=256)
        merged = archive(("11beat/first.u3", arcade), ("mtetrisc/nus-zcaj.u4", e90))
        titles = (("11beat.zip", archive(("parent/renamed.u3", arcade)), False, 320),
                  ("11beat.u3", arcade, False, 320),
                  ("mtetrisc.zip", merged, True, 256),
                  ("combined.zip#11beat/first.u3", merged, False, 320))
        assert not load("combined.zip", merged)
        for name, data, is_e90, vi_width in titles:
            assert load(name, data), name
            assert buttons[0, 2] == b"Insert Coin" and buttons[0, 15] == b"Test"
            assert core.retro_get_memory_size(2) == (0x400000 if is_e90 else 0x800000)
            held = 1 << 2
            last_frame = None
            core.retro_run()
            core.retro_run()
            assert read(0x600) == 0x1234, f"SDRAM access from {name}"
            assert read(0x604) == (0xFFFFFFFE if is_e90 else 0xFFFBFFFF), (name, hex(read(0x604)))
            assert read(0x608) == 0x5678, f"upper SDRAM bank from {name}"
            assert (read(0x60C), read(0x610)) == (1, 0), f"overlay status from {name}"
            frame, width, pitch = last_frame
            x = 54 * width // vi_width
            def pixel(column, row):
                offset = row * pitch + column * 4
                return frame[offset:offset + 4]
            assert pixel(x, 27) == b"\x00\x00\xff\xff", f"block from {name}"
            assert pixel(x, 43) == b"\x42\x42\x42\xff", f"separator edge from {name}"
            assert pixel(57 * width // vi_width, 43)[:3] == bytes(3), f"separator center from {name}"
            size = core.retro_serialize_size()
            state = c.create_string_buffer(size)
            assert core.retro_serialize(state, size)
            assert c.c_uint32.from_buffer(state, size - 0x800000).value == 0x1234
            assert c.c_uint32.from_buffer(state, size - 0x400000).value == 0x5678
            assert c.c_uint32.from_buffer(state, size - 0x800000 - 4).value == 1, name
            assert not core.retro_unserialize(state, size - 1)
            assert core.retro_unserialize(state, size)
            legacy_size = size - 0x400000
            state[8:12] = words(0x00012600)
            assert core.retro_unserialize(state, legacy_size)
            assert core.retro_serialize(state, size)
            assert c.c_uint32.from_buffer(state, size - 0x400000).value == 0
            core.retro_reset()
            core.retro_run()
            core.retro_run()
            assert read(0x600) == 0x1234, f"restart from {name}"
            core.retro_unload_game()

        star = aleck_image(size=0xC00000, header_crc=(0x4FEE467A, 0x86EA116C))
        assert load("rotated.v64", star), "raw identification by header checksums"
        core.retro_run()
        assert read(0x614) == 0x7FCFFFFF
        options.update({b"n64emu_aleck64_test": b"enabled", b"n64emu_aleck64_difficulty": b"Hard",
                        b"n64emu_aleck64_coinage": b"1 coin / 2 credits"})
        options_updated = True
        core.retro_run()
        assert read(0x614) == 0x7E4DFFFF, hex(read(0x614))
        core.retro_unload_game()
        for key in tuple(options):
            if key.startswith(b"n64emu_aleck64_"):
                del options[key]

        mayjin = aleck_image(header_crc=(0x4D6C646B, 0xB98AEEB5), execute_sdram=True)
        assert load("mayjin3.v64", mayjin)
        core.retro_run()
        assert read(0x620) == 0x4567, "execute from upper SDRAM through a 4 MiB TLB page"
        core.retro_unload_game()

        image = ique_image()
        with tempfile.TemporaryDirectory() as directory:
            base = Path(directory)
            system_directory = str(base).encode()
            zip_path = base / "11beat.zip"
            zip_path.write_bytes(archive(("nus-zhaj.u3", arcade)))
            assert load(zip_path)
            core.retro_unload_game()

            # This LZMA2 archive holds two synthetic 16 MiB Hi Pai chips,
            # with the second chip first in the archive's member order.
            seven_zip = Path(__file__).resolve().parent / "fixtures/aleck64_hipai.7z"
            first_chip = aleck_image(size=0x1000000, header_crc=(0xB921FCDF, 0xF7DF8D9B), chip_crc=0xEB4B96D0)
            assert not load("partial.u3", first_chip)
            assert not load("partial.zip", archive(("ua2011-all02.u3", first_chip)))
            held = 0
            keyboard.add(ord("b"))
            member_path = f"{seven_zip}#ua2011-alh02.u4"
            for path, data in ((seven_zip, None), (member_path, None), (member_path, bytes(0x2000)),
                               ("hipai.7z", seven_zip.read_bytes())):
                assert load(path, data), path
                core.retro_run()
                core.retro_run()
                assert buttons[0, 0] == b"Mahjong A"
                assert read(0x614) == 0xFFC7FFFF
                assert read(0x618) == 0xFFFDFFFF, (path, hex(read(0x618)))
                assert read(0x61C) == 0xCAFE1234, f"second program chip from {path}"
                core.retro_unload_game()
            keyboard.clear()

            package_image, cmd, app, common_key, title_key = encrypted_app()
            cmd_path = base / "title.cmd"
            app_path = base / "000ABCDE.APP"
            cmd_path.write_bytes(cmd)
            assert not load(cmd_path)
            app_path.write_bytes(app)
            assert not load(cmd_path)
            keys = base / "n64emu_iquekeys.txt"
            keys.write_text(f"common = {bytes(16).hex()}\n", encoding="ascii")
            assert not load(cmd_path, cmd)
            keys.write_text(f"common = {common_key.hex()}\ncommon = {common_key.hex()}\n", encoding="ascii")
            assert not load(cmd_path, cmd)
            keys.write_text(f"common = {common_key.hex()}\n", encoding="ascii")
            assert load(cmd_path, cmd)
            core.retro_run()
            assert read(0x35C) == 0x807D0000 and read(0x360) == 0x800
            assert read(0x604) == 0
            assert c.c_uint8.from_address(core.retro_get_memory_data(0)).value == 0x5A
            core.retro_unload_game()

            keys.unlink()
            key_path = base / "ique_common_key.bin"
            key_path.write_bytes(common_key)
            assert load(cmd_path)
            core.retro_unload_game()
            key_path.unlink()
            (base / "000ABCDE_title_key.bin").write_bytes(title_key)
            (base / "000ABCDE.CMD").write_bytes(cmd)
            assert load(app_path, app)
            core.retro_unload_game()

            (base / "000ABCDE_title_key.bin").unlink()
            keys.write_bytes(("\ufeff# key list\r\n\r\n"
                              f"common = {bytes(16).hex()}\r\n"
                              f"12345678 {bytes(16).hex()}\r\n"
                              f"  000abcde = {title_key.hex().upper()}  # game").encode())
            assert load(cmd_path)
            core.retro_run()
            assert read(0x35C) == 0x807D0000 and read(0x360) == 0x800
            core.retro_unload_game()
            with keys.open("a", encoding="utf-8") as file:
                file.write(f"\n000ABCDE={title_key.hex()}\n")
            assert not load(cmd_path)
            keys.write_text("000ABCDE = invalid-key\n", encoding="utf-8")
            assert not load(cmd_path)
            alias_cmd = base / "000FABCD.CMD"
            alias_cmd.write_bytes(cmd)
            keys.write_text(f"000fabcd.CmD = {title_key.hex()}\n", encoding="ascii")
            assert not load(cmd_path)
            assert load(alias_cmd)
            core.retro_run()
            assert read(0x604) == 0
            core.retro_unload_game()
            app_path.write_bytes(app[:-1] + bytes([app[-1] ^ 1]))
            assert not load(alias_cmd)
            keys.unlink()
            app_path.write_bytes(package_image)
            assert load(cmd_path)
            core.retro_unload_game()

            # CDN downloads can use the decimal content ID with no extension.
            app_path.unlink()
            cdn_path = base / str(0xABCDE)
            cdn_path.write_bytes(app)
            keys.write_text(f"common = {common_key.hex()}\n", encoding="ascii")
            assert load(cmd_path)
            core.retro_run()
            assert read(0x35C) == 0x807D0000 and read(0x360) == 0x800
            core.retro_unload_game()

            package = base / "iQue Game.zip"
            package.write_bytes(archive(("game/Title.CMD", cmd), ("game/000abcde.APP", app)))
            for path, data in ((package, None), (package, package.read_bytes()),
                               (f"{package}#game/Title.CMD", None),
                               (f"{package}#game/000abcde.APP", app)):
                assert load(path, data), path
                core.retro_run()
                assert read(0x35C) == 0x807D0000 and read(0x360) == 0x800
                core.retro_unload_game()

            keys.write_text(f"common = {bytes(16).hex()}\n", encoding="ascii")
            assert not load(package)
            keys.unlink()
            package.with_suffix(".key").write_bytes(title_key)
            package.write_bytes(archive(("000FABCD.cmd", cmd), (cdn_path.name, app)))
            assert load(package)
            core.retro_unload_game()
            package.with_suffix(".key").unlink()
            keys.write_text(f"000FABCD = {title_key.hex()}\n", encoding="ascii")
            assert load(package)
            core.retro_unload_game()
            package.write_bytes(archive(("game/000FABCD.cmd", cmd), ("other/000abcde.app", app)))
            assert not load(package)

        titles = (("bare.z64", image), ("prefixed.z64", bytes(32) + image),
                  ("app.zip", archive(("game.APP", image))))
        for name, data in titles:
            assert load(name, data), name
            assert buttons[0, 2] == b"L Shoulder"
            assert core.retro_get_memory_size(2) == 0x800000
            saved_byte = c.c_uint8.from_address(core.retro_get_memory_data(0))
            saved_byte.value = 0x36
            core.retro_run()
            result = (read(0x600), read(0x604), read(0x608))
            assert result == (0x140, 0, 0x36), (name, result)
            assert saved_byte.value == 0x5A, name
            core.retro_reset()
            core.retro_run()
            core.retro_run()
            assert read(0x608) == 0x5A, name
            core.retro_unload_game()
    finally:
        core.retro_deinit()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("core", type=Path)
    verify(parser.parse_args().core)
    print("Aleck64 and iQue content, guest I/O, state and reset checks passed")

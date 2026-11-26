"""Exercise scripts/fetch-official-tsf.py on a synthetic Inno Setup payload; no network, no real installer."""
import hashlib
import importlib.util
import io
import json
import lzma
from pathlib import Path
import random
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "scripts/fetch-official-tsf.py"
spec = importlib.util.spec_from_file_location("fetch_official_tsf", SCRIPT)
fetch = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fetch)

BLOCK = 0x10000


def call_filter(data: bytes) -> bytes:
    """Inno Setup's TransformCallInstructions with Encode=True, written the way the Pascal reads.

    The script under test only implements the inverse, as one pass over the whole file. This is
    the forward direction in its original shape -- one 64 KiB buffer at a time, each stopping four
    bytes short of its end -- so the two are independent statements of the same format.
    """
    out = bytearray(data)
    for start in range(0, len(out), BLOCK):
        size = min(BLOCK, len(out) - start)
        if size < 5:
            continue
        limit = size - 4
        i = 0
        while i < limit:
            if out[start + i] in (0xE8, 0xE9):
                i += 1
                at = start + i
                if out[at + 3] in (0x00, 0xFF):
                    address = (at + 4) & 0xFFFFFF
                    relative = out[at] | (out[at + 1] << 8) | (out[at + 2] << 16)
                    if relative & 0x800000:
                        out[at + 3] ^= 0xFF
                    relative = (relative + address) & 0xFFFFFF
                    out[at] = relative & 0xFF
                    out[at + 1] = (relative >> 8) & 0xFF
                    out[at + 2] = (relative >> 16) & 0xFF
                i += 4
            else:
                i += 1
    return bytes(out)


def make_pe(machine: str, code_size: int, seed: int) -> bytes:
    """A minimal signed-looking PE: headers, one section full of CALL/JMP look-alikes, a certificate blob."""
    pe32_plus = machine == "x64"
    pe_offset = 0x80
    optional_size = 240 if pe32_plus else 224
    headers_size = 0x400
    generator = random.Random(seed)
    code = bytearray(generator.randbytes(code_size))
    # Plenty of real-looking instructions: E8/E9 followed by a rel32 whose top byte is 00 or FF,
    # with both signs so the high-byte flip is exercised.
    for position in range(16, code_size - 8, 97):
        code[position] = generator.choice((0xE8, 0xE9))
        code[position + 4] = generator.choice((0x00, 0xFF))
    # One opcode inside the last four bytes of a 64 KiB block (file offset 0xFFFD), which the
    # transform must leave alone.
    edge = BLOCK - 3 - headers_size
    if 16 < edge < code_size - 8:
        # Nothing before it may reach into those bytes as an operand, or the test could not tell.
        code[edge - 8:edge] = b"\x90" * 8
        code[edge] = 0xE8
        code[edge + 4] = 0x00
    certificate = b"\x30\x82" + generator.randbytes(1022)

    header = bytearray(headers_size)
    header[0:2] = b"MZ"
    struct.pack_into("<I", header, 0x3C, pe_offset)
    header[pe_offset:pe_offset + 4] = b"PE\0\0"
    struct.pack_into("<HH", header, pe_offset + 4, fetch.MACHINES[machine], 1)
    struct.pack_into("<H", header, pe_offset + 20, optional_size)
    struct.pack_into("<H", header, pe_offset + 24, 0x20B if pe32_plus else 0x10B)
    directories = pe_offset + 24 + (112 if pe32_plus else 96)
    struct.pack_into("<II", header, directories + 8 * 4, headers_size + code_size, len(certificate))
    section = pe_offset + 24 + optional_size
    header[section:section + 8] = b".text\0\0\0"
    struct.pack_into("<II", header, section + 16, code_size, headers_size)
    return bytes(header) + bytes(code) + certificate


def make_installer(members: list[bytes]) -> bytes:
    """Setup stub + the solid LZMA2 stream Inno Setup writes after its `zlb\\x1a` chunk magic."""
    generator = random.Random(7)
    stream = bytearray()
    for member in members:
        # Unrelated files around each binary, with stray MZ bytes that are not PE headers.
        stream += b"THIRD PARTY NOTICES\r\n" * 200 + b"MZ is not always a program\r\n" + generator.randbytes(5000)
        stream += call_filter(member)
    stream += b"MZ" + generator.randbytes(3000)
    properties = 16  # LZMA2 dictionary size 1 MiB
    compressor = lzma.LZMACompressor(format=lzma.FORMAT_RAW,
                                     filters=[{"id": lzma.FILTER_LZMA2, "dict_size": 1 << 20}])
    compressed = compressor.compress(bytes(stream)) + compressor.flush()
    return (b"MZ" + b"\0" * 510
            # Two decoys: a magic followed by an impossible property byte, and one followed by garbage.
            + fetch.CHUNK_MAGIC + b"\xff" + b"not a stream"
            + fetch.CHUNK_MAGIC + bytes([properties]) + generator.randbytes(300)
            + fetch.CHUNK_MAGIC + bytes([properties]) + compressed + b"trailing setup data")


class FetchOfficialTsfTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.x86 = make_pe("x86", 150_000, seed=1)
        cls.x64 = make_pe("x64", 210_000, seed=2)
        cls.installer = make_installer([cls.x86, cls.x64])

    def files(self):
        return {
            "32/MetasequoiaImeTsf.dll": {"machine": "x86", "size": len(self.x86),
                                         "sha256": hashlib.sha256(self.x86).hexdigest()},
            "64/MetasequoiaImeTsf.dll": {"machine": "x64", "size": len(self.x64),
                                         "sha256": hashlib.sha256(self.x64).hexdigest()},
        }

    def workspace(self, temporary, files=None, installer_sha256=None):
        root = Path(temporary)
        installer = root / "upstream" / "MetasequoiaIME_Setup_v9.9.9.exe"
        installer.parent.mkdir()
        installer.write_bytes(self.installer)
        lock = root / "official-tsf.lock.json"
        lock.write_text(json.dumps({
            "schema_version": 1, "version": "9.9.9",
            "installer": {"name": installer.name, "url": "https://example.invalid/" + installer.name,
                          "size": len(self.installer),
                          "sha256": installer_sha256 or hashlib.sha256(self.installer).hexdigest()},
            "files": files or self.files()}), encoding="utf-8")
        return installer, lock, root / "out"

    def run_script(self, *arguments):
        return subprocess.run([sys.executable, "-X", "utf8", str(SCRIPT), *map(str, arguments)],
                              capture_output=True, text=True, encoding="utf-8")

    def test_the_call_filter_is_undone_exactly(self):
        for original in (self.x86, self.x64):
            encoded = call_filter(original)
            # The fixture has to actually exercise the transform, or the round trip proves nothing.
            self.assertNotEqual(encoded, original)
            self.assertEqual(fetch.undo_call_filter(encoded), original)
        # The opcode in the last four bytes of the first 64 KiB block is left alone by both directions.
        self.assertEqual(call_filter(self.x86)[BLOCK - 3:BLOCK + 2], self.x86[BLOCK - 3:BLOCK + 2])

    def test_pe_extent_covers_the_signature_after_the_last_section(self):
        self.assertEqual(fetch.pe_extent(self.x86[:fetch.HEADER_WINDOW]), (len(self.x86), fetch.MACHINES["x86"]))
        self.assertEqual(fetch.pe_extent(self.x64[:fetch.HEADER_WINDOW]), (len(self.x64), fetch.MACHINES["x64"]))
        self.assertIsNone(fetch.pe_extent(b"MZ is not always a program" + b"\0" * 4096))

    def test_both_dlls_are_carved_bit_exactly_out_of_the_solid_stream(self):
        with tempfile.TemporaryDirectory() as temporary:
            installer, lock, output = self.workspace(temporary)
            result = self.run_script("--lock", lock, "--installer", installer, "--output", output)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual((output / "32/MetasequoiaImeTsf.dll").read_bytes(), self.x86)
            self.assertEqual((output / "64/MetasequoiaImeTsf.dll").read_bytes(), self.x64)
            self.assertEqual(self.run_script("--lock", lock, "--output", output, "--verify").returncode, 0)

            # Idempotent: a directory that already matches the lock needs neither installer nor network.
            again = self.run_script("--lock", lock, "--installer", Path(temporary) / "missing.exe", "--output", output)
            self.assertEqual(again.returncode, 0, again.stderr)

            # A replaced DLL -- locally built, re-signed, truncated -- is not the pinned one.
            (output / "64/MetasequoiaImeTsf.dll").write_bytes(self.x64[:-1] + b"\0")
            self.assertNotEqual(self.run_script("--lock", lock, "--output", output, "--verify").returncode, 0)
            repaired = self.run_script("--lock", lock, "--installer", installer, "--output", output)
            self.assertEqual(repaired.returncode, 0, repaired.stderr)
            self.assertEqual((output / "64/MetasequoiaImeTsf.dll").read_bytes(), self.x64)

    def test_an_installer_that_is_not_the_pinned_one_is_refused(self):
        with tempfile.TemporaryDirectory() as temporary:
            installer, lock, output = self.workspace(temporary, installer_sha256="0" * 64)
            result = self.run_script("--lock", lock, "--installer", installer, "--output", output)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("SHA256", result.stderr)
            self.assertFalse(output.exists())

    def test_a_dll_that_does_not_match_its_pin_is_never_written(self):
        files = self.files()
        files["64/MetasequoiaImeTsf.dll"]["sha256"] = "f" * 64
        with tempfile.TemporaryDirectory() as temporary:
            installer, lock, output = self.workspace(temporary, files=files)
            result = self.run_script("--lock", lock, "--installer", installer, "--output", output)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("64/MetasequoiaImeTsf.dll", result.stderr)
            # Not even the DLL that did match: the output is the pair or nothing.
            self.assertFalse(output.exists())

    def test_the_installer_is_downloaded_once_and_verified(self):
        requested = []

        class Response(io.BytesIO):
            def __enter__(self):
                return self

            def __exit__(self, *_):
                self.close()

        def open_url(request, timeout):
            requested.append(request.full_url)
            return Response(self.installer)

        with tempfile.TemporaryDirectory() as temporary:
            _, lock, output = self.workspace(temporary)
            pin = fetch.load_lock(lock)["installer"]
            target = Path(temporary) / "cache" / pin["name"]
            with mock.patch.object(fetch.urllib.request, "urlopen", side_effect=open_url):
                fetch.download(pin["url"], target, pin["size"])
            self.assertEqual(requested, [pin["url"]])
            fetch.check_installer(target, pin)
            self.assertEqual([path.name for path in target.parent.iterdir()], [pin["name"]])
            target.write_bytes(self.installer[:-1])
            with self.assertRaises(ValueError):
                fetch.check_installer(target, pin)

    def test_the_committed_lock_pins_the_upstream_release(self):
        lock = fetch.load_lock(fetch.DEFAULT_LOCK)
        installer = lock["installer"]
        self.assertRegex(installer["url"],
                         r"^https://github\.com/metasequoiaime/MSIME-Windows/releases/download/v[\d.]+/"
                         r"MetasequoiaIME_Setup_v[\d.]+\.exe$")
        self.assertTrue(installer["url"].endswith("/" + installer["name"]))
        self.assertIn(f"/v{lock['version']}/", installer["url"])
        self.assertEqual(set(lock["files"]), {"32/MetasequoiaImeTsf.dll", "64/MetasequoiaImeTsf.dll"})
        self.assertNotEqual(lock["files"]["32/MetasequoiaImeTsf.dll"]["sha256"],
                            lock["files"]["64/MetasequoiaImeTsf.dll"]["sha256"])
        # A lock that cannot say which file is which, or that leaves a digest out, is rejected.
        with tempfile.TemporaryDirectory() as temporary:
            broken = Path(temporary) / "lock.json"
            for mutate in (lambda data: data["files"].pop("32/MetasequoiaImeTsf.dll"),
                           lambda data: data["files"]["64/MetasequoiaImeTsf.dll"].update(sha256="abc"),
                           lambda data: data["files"]["32/MetasequoiaImeTsf.dll"].update(machine="x64"),
                           lambda data: data["installer"].update(url="http://example.invalid/setup.exe")):
                data = json.loads(fetch.DEFAULT_LOCK.read_text(encoding="utf-8"))
                mutate(data)
                broken.write_text(json.dumps(data), encoding="utf-8")
                with self.assertRaises(ValueError):
                    fetch.load_lock(broken)


if __name__ == "__main__":
    unittest.main()

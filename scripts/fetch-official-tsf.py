#!/usr/bin/env python3
"""取官方已签名的 TSF DLL（MetasequoiaImeTsf.dll，32 位与 64 位），供打包直接使用。

本 fork 没有公网受信任的代码签名证书，而游戏反作弊与 Trusted Mode 宿主只加载「位于系统目录且带受信任
签名」的输入法 DLL，所以安装包里的 TSF DLL 不在本地编译，而是原样取上游官方安装包里的那两份。
本脚本只用 Python 标准库：

  1. 下载 official-tsf.lock.json 钉住的官方安装包（或用 --installer 复用本地副本），核对大小与 SHA256；
  2. 官方安装包是 Inno Setup 的固实 LZMA2 流：找到 `zlb\\x1a` 数据块，按其后的属性字节得到字典大小，
     做 raw LZMA2 解码；
  3. 在解出的流里找 PE 文件，撤销 Inno Setup 对 x86 CALL/JMP 指令做的地址变换，按节表与证书目录
     算出文件长度切出来；
  4. 只接受 SHA256 与锁文件逐字节一致的结果，写成 <输出目录>/32/MetasequoiaImeTsf.dll 与
     <输出目录>/64/MetasequoiaImeTsf.dll。

锁里的摘要是在 Authenticode 状态为 Valid 的文件上算的，摘要一致即签名原样保留。
installer/Prepare-PackageFiles.ps1 取用这个目录时还会再核对一遍摘要与签名。

用法：
    python scripts/fetch-official-tsf.py                          # 下载并解出到 <仓库>/official-tsf
    python scripts/fetch-official-tsf.py --installer <本地安装包>   # 不联网
    python scripts/fetch-official-tsf.py --verify                 # 只核对已有输出目录
"""

from __future__ import annotations

import argparse
import hashlib
import json
import lzma
import os
import re
import struct
import sys
import tempfile
import urllib.error
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_LOCK = Path(__file__).with_name("official-tsf.lock.json")
DEFAULT_OUTPUT = ROOT / "official-tsf"

CHUNK_MAGIC = b"zlb\x1a"
MACHINES = {"x86": 0x014C, "x64": 0x8664}
# 解析 PE 头最多要看这么多字节（DOS 头 + PE 头 + 节表）。
HEADER_WINDOW = 4096
# Inno Setup 按 64 KiB 的缓冲区做 CALL/JMP 变换，每块最后 4 个字节里的操作码不变换。
CALL_FILTER_BLOCK = 0x10000
_CALL_OPCODE = re.compile(b"[\xe8\xe9]")
_SHA256 = re.compile(r"[0-9a-f]{64}\Z")


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with Path(path).open("rb") as stream:
        for chunk in iter(lambda: stream.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def load_lock(path: Path) -> dict:
    lock = json.loads(Path(path).read_text(encoding="utf-8"))
    if lock.get("schema_version") != 1:
        raise ValueError("不支持的 official-tsf 锁文件版本")
    installer = lock.get("installer", {})
    if (not str(installer.get("url", "")).startswith("https://") or type(installer.get("size")) is not int or
            not _SHA256.fullmatch(installer.get("sha256", "")) or
            Path(installer.get("name", "")).name != installer.get("name") or not installer.get("name")):
        raise ValueError("锁文件的 installer 段不完整")
    files = lock.get("files", {})
    if set(files) != {"32/MetasequoiaImeTsf.dll", "64/MetasequoiaImeTsf.dll"}:
        raise ValueError("锁文件必须恰好钉住 32/ 与 64/ 两个 MetasequoiaImeTsf.dll")
    for name, entry in files.items():
        if (entry.get("machine") not in MACHINES or type(entry.get("size")) is not int or entry["size"] <= 0 or
                not _SHA256.fullmatch(entry.get("sha256", ""))):
            raise ValueError(f"锁文件的条目不完整：{name}")
    if files["32/MetasequoiaImeTsf.dll"]["machine"] != "x86" or files["64/MetasequoiaImeTsf.dll"]["machine"] != "x64":
        raise ValueError("32/ 必须是 x86，64/ 必须是 x64")
    return lock


def lzma2_dictionary_size(prop: int) -> int:
    """LZMA2 属性字节到字典大小（xz 规范）。"""
    if prop > 40:
        raise ValueError(f"无效的 LZMA2 属性字节：{prop}")
    if prop == 40:
        return 0xFFFFFFFF
    return (2 | (prop & 1)) << (prop // 2 + 11)


def undo_call_filter(data: bytes) -> bytes:
    """撤销 Inno Setup 的 CALL/JMP 变换（TransformCallInstructions，5.3.9 起的版本）。

    压缩前 Inno Setup 把 E8/E9 后面的 32 位相对地址改成相对文件开头的地址，提高压缩率：只动低 24 位
    （回绕），原相对地址的第 23 位为 1 时把最高字节按位取反；最高字节不是 00/FF 的不认作指令。变换以
    文件开头为起点、按 64 KiB 一块进行，每块最后 4 个字节里出现的操作码原样跳过。
    """
    buffer = bytearray(data)
    size = len(buffer)
    position = 0
    while True:
        match = _CALL_OPCODE.search(buffer, position)
        if not match:
            break
        opcode = match.start()
        operand = opcode + 1
        if CALL_FILTER_BLOCK - (opcode % CALL_FILTER_BLOCK) < 5:
            position = operand
            continue
        if operand + 4 > size:
            break
        if buffer[operand + 3] in (0x00, 0xFF):
            address = (operand + 4) & 0xFFFFFF
            relative = buffer[operand] | (buffer[operand + 1] << 8) | (buffer[operand + 2] << 16)
            relative = (relative - address) & 0xFFFFFF
            buffer[operand] = relative & 0xFF
            buffer[operand + 1] = (relative >> 8) & 0xFF
            buffer[operand + 2] = (relative >> 16) & 0xFF
            if relative & 0x800000:
                buffer[operand + 3] ^= 0xFF
        position = operand + 4
    return bytes(buffer)


def pe_extent(header: bytes) -> tuple[int, int] | None:
    """从 PE 头算出 (文件长度, machine)；不是 PE 或头不完整时返回 None。

    文件长度取「最后一个节的原始数据末尾」与「证书目录末尾」的较大者：Authenticode 签名追加在节之后，
    不属于任何节。
    """
    if len(header) < 0x40 or header[:2] != b"MZ":
        return None
    pe_offset = struct.unpack_from("<I", header, 0x3C)[0]
    if pe_offset < 0x40 or pe_offset > 0x400 or pe_offset + 0x108 > len(header):
        return None
    if header[pe_offset:pe_offset + 4] != b"PE\0\0":
        return None
    machine, section_count = struct.unpack_from("<HH", header, pe_offset + 4)
    optional_size = struct.unpack_from("<H", header, pe_offset + 20)[0]
    magic = struct.unpack_from("<H", header, pe_offset + 24)[0]
    if magic not in (0x10B, 0x20B) or section_count == 0 or section_count > 40:
        return None
    directories = pe_offset + 24 + (96 if magic == 0x10B else 112)
    # 数据目录第 4 项是证书表；它的「地址」是文件偏移而不是 RVA。
    certificate_offset, certificate_size = struct.unpack_from("<II", header, directories + 8 * 4)
    sections = pe_offset + 24 + optional_size
    end = 0
    for index in range(section_count):
        entry = sections + 40 * index
        if entry + 40 > len(header):
            return None
        raw_size, raw_offset = struct.unpack_from("<II", header, entry + 16)
        end = max(end, raw_offset + raw_size)
    if certificate_offset and certificate_size:
        end = max(end, certificate_offset + certificate_size)
    return end, machine


class Carver:
    """边解压边在固实流里找锁文件钉住的 PE，全部找到就可以提前停止。"""

    def __init__(self, wanted: dict[str, dict]):
        self.wanted = wanted
        self.found: dict[str, bytes] = {}
        self._sizes = {(entry["size"], MACHINES[entry["machine"]]) for entry in wanted.values()}
        self._buffer = bytearray()
        self._base = 0      # _buffer[0] 在整个流里的偏移
        self._scan = 0      # 下一次找 MZ 的起点（流内偏移）
        self._pending: list[tuple[int, int]] = []  # 等数据到齐的候选：(流内偏移, 长度)

    @property
    def done(self) -> bool:
        return len(self.found) == len(self.wanted)

    def feed(self, data: bytes, final: bool = False) -> None:
        self._buffer += data
        end = self._base + len(self._buffer)
        # 头还没到齐的 MZ 留到下一批再看；流结束时把剩下的都看完。
        limit = end if final else end - HEADER_WINDOW
        while self._scan < limit and not self.done:
            index = self._buffer.find(b"MZ", self._scan - self._base, max(limit - self._base, 0) + 1)
            if index < 0 or self._base + index >= limit:
                self._scan = max(self._scan, limit - 1)
                break
            offset = self._base + index
            self._scan = offset + 2
            head = bytes(self._buffer[index:index + HEADER_WINDOW])
            # 头部里碰巧有 E8/E9 时变换会改动头部字段，所以变换前后两种读法都试。
            for candidate in (undo_call_filter(head), head):
                extent = pe_extent(candidate)
                if extent and extent in self._sizes and (offset, extent[0]) not in self._pending:
                    self._pending.append((offset, extent[0]))
        self._resolve(end)
        self._trim()

    def _resolve(self, end: int) -> None:
        remaining = []
        for offset, size in self._pending:
            if offset + size > end:
                remaining.append((offset, size))
                continue
            raw = bytes(self._buffer[offset - self._base:offset - self._base + size])
            for body in (undo_call_filter(raw), raw):
                digest = sha256_bytes(body)
                for name, entry in self.wanted.items():
                    if name not in self.found and entry["size"] == size and entry["sha256"] == digest:
                        self.found[name] = body
        self._pending = remaining

    def _trim(self) -> None:
        keep = min([self._scan - 1] + [offset for offset, _ in self._pending])
        drop = keep - self._base
        if drop > (32 << 20):
            del self._buffer[:drop]
            self._base += drop


def carve(installer: Path, wanted: dict[str, dict]) -> dict[str, bytes]:
    data = Path(installer).read_bytes()
    starts = [match.start() for match in re.finditer(re.escape(CHUNK_MAGIC), data)]
    if not starts:
        raise ValueError("安装包里找不到 Inno Setup 的数据块（zlb\\x1a）")
    best: dict[str, bytes] = {}
    for start in starts:
        try:
            dictionary = lzma2_dictionary_size(data[start + 4])
        except (ValueError, IndexError):
            continue
        decoder = lzma.LZMADecompressor(format=lzma.FORMAT_RAW,
                                        filters=[{"id": lzma.FILTER_LZMA2, "dict_size": dictionary}])
        carver = Carver(wanted)
        position = start + 5
        try:
            while position < len(data) and not decoder.eof and not carver.done:
                carver.feed(decoder.decompress(data[position:position + (1 << 22)]))
                position += 1 << 22
            if not carver.done:
                carver.feed(b"", final=True)
        except lzma.LZMAError:
            # 压缩数据里碰巧出现的魔数：解不动就换下一个候选位置。
            pass
        if carver.done:
            return carver.found
        if len(carver.found) > len(best):
            best = carver.found
    missing = sorted(set(wanted) - set(best))
    raise ValueError("安装包里没有与锁文件摘要一致的文件：" + ", ".join(missing))


def download(url: str, target: Path, expected_size: int, attempts: int = 3) -> None:
    target.parent.mkdir(parents=True, exist_ok=True)
    last_error: Exception | None = None
    for attempt in range(1, attempts + 1):
        temporary_name = None
        try:
            request = urllib.request.Request(url, headers={"User-Agent": "msime-fetch-official-tsf"})
            with urllib.request.urlopen(request, timeout=120) as response:
                with tempfile.NamedTemporaryFile(dir=target.parent, delete=False, suffix=".part") as temporary:
                    temporary_name = temporary.name
                    received = 0
                    reported = -1
                    for chunk in iter(lambda: response.read(1 << 20), b""):
                        temporary.write(chunk)
                        received += len(chunk)
                        percent = received * 100 // expected_size if expected_size else 0
                        if percent // 10 != reported:
                            reported = percent // 10
                            print(f"  已下载 {received / (1 << 20):.1f} MB（{min(percent, 100)}%）", flush=True)
            os.replace(temporary_name, target)
            return
        except (urllib.error.URLError, TimeoutError, OSError) as error:
            last_error = error
            print(f"  第 {attempt} 次下载失败：{error}", file=sys.stderr)
            if temporary_name:
                try:
                    Path(temporary_name).unlink()
                except OSError:
                    pass
    raise ValueError(f"无法下载 {url}：{last_error}") from last_error


def check_installer(path: Path, pin: dict) -> None:
    size = path.stat().st_size
    if size != pin["size"]:
        raise ValueError(f"官方安装包大小不符：期望 {pin['size']}，实得 {size}（{path}）")
    actual = sha256_file(path)
    if actual != pin["sha256"]:
        raise ValueError(f"官方安装包 SHA256 不符：期望 {pin['sha256']}，实得 {actual}（{path}）")


def verify_output(output: Path, files: dict[str, dict]) -> list[str]:
    """返回与锁不一致的条目说明；空列表表示输出目录可用。"""
    problems = []
    for name, entry in files.items():
        path = output / name
        if not path.is_file():
            problems.append(f"{name} 不存在")
            continue
        actual = sha256_file(path)
        if path.stat().st_size != entry["size"] or actual != entry["sha256"]:
            problems.append(f"{name} 的 SHA256 是 {actual}，锁文件要求 {entry['sha256']}")
    return problems


def write_output(output: Path, extracted: dict[str, bytes]) -> None:
    for name, body in extracted.items():
        path = output / name
        path.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as temporary:
            temporary.write(body)
            temporary_name = temporary.name
        os.replace(temporary_name, path)


def main() -> None:
    # Windows 上 stdout 可能是 cp1252/cp936 管道，打印不了的字符写成 \uXXXX，别让日志把脚本弄挂。
    for stream in (sys.stdout, sys.stderr):
        stream.reconfigure(errors="backslashreplace")
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--lock", type=Path, default=DEFAULT_LOCK, help="钉住来源与摘要的锁文件")
    parser.add_argument("--output", type=Path, default=DEFAULT_OUTPUT,
                        help="输出目录，写入 32/ 与 64/ 两个子目录（默认 <仓库>/official-tsf）")
    parser.add_argument("--installer", type=Path, help="复用本地的官方安装包，不下载")
    parser.add_argument("--download-dir", type=Path,
                        help="下载的官方安装包放在哪里（默认 <输出目录>/.download，下次直接复用）")
    parser.add_argument("--force", action="store_true", help="输出目录已经与锁一致时也重新解出")
    parser.add_argument("--verify", action="store_true", help="只核对输出目录，不下载也不写入")
    args = parser.parse_args()

    lock = load_lock(args.lock)
    files = lock["files"]
    problems = verify_output(args.output, files)
    if args.verify:
        if problems:
            raise ValueError("官方 TSF DLL 与锁文件不一致：" + "；".join(problems))
        print(f"官方 TSF DLL（v{lock.get('version', '?')}）与锁文件一致：{args.output}")
        return
    if not problems and not args.force:
        print(f"官方 TSF DLL（v{lock.get('version', '?')}）已就绪：{args.output}")
        return

    pin = lock["installer"]
    if args.installer:
        installer = args.installer
        if not installer.is_file():
            raise ValueError(f"找不到官方安装包：{installer}")
        check_installer(installer, pin)
    else:
        installer = (args.download_dir or args.output / ".download") / pin["name"]
        reusable = False
        if installer.is_file():
            try:
                check_installer(installer, pin)
                reusable = True
            except ValueError:
                installer.unlink()
        if not reusable:
            print(f"下载官方安装包 {pin['url']}")
            download(pin["url"], installer, pin["size"])
            check_installer(installer, pin)
    print(f"官方安装包校验通过：{installer}")

    extracted = carve(installer, files)
    write_output(args.output, extracted)
    problems = verify_output(args.output, files)
    if problems:
        raise ValueError("写出的文件与锁文件不一致：" + "；".join(problems))
    for name, entry in sorted(files.items()):
        print(f"  {name}  {entry['size']} 字节  sha256 {entry['sha256']}")
    print(f"官方 TSF DLL（v{lock.get('version', '?')}）已解出到 {args.output}")


if __name__ == "__main__":
    try:
        main()
    except (ValueError, KeyError, OSError) as error:
        raise SystemExit(f"取官方 TSF DLL 失败：{error}") from error

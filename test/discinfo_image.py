"""Exercise the actual Windows shell on a disposable disk image."""
import sys
import hashlib
import re
from pathlib import Path
import struct
import subprocess
import tempfile

EXE = Path(sys.argv[1]).resolve()


def make_disc(path, serial, *, stride=2048, header=0, prefix=0):
    image = bytearray(stride * (prefix + 23))

    def sector(lba):
        return (prefix + lba) * stride + header

    pvd = sector(16)
    image[pvd:pvd+7] = b"\x01CD001\x01"
    struct.pack_into("<I", image, pvd + 80, 23)
    image[pvd + 156] = 34
    struct.pack_into("<I", image, pvd + 158, 20)
    struct.pack_into("<I", image, pvd + 166, 2048)
    root = sector(20)
    name = b"SYSTEM.CNF;1"
    config = f"BOOT = cdrom:\\{serial};1\r\nVER = 1.05\r\n".encode()
    image[root] = 46
    struct.pack_into("<I", image, root + 2, 21)
    struct.pack_into("<I", image, root + 10, len(config))
    image[root + 32] = len(name)
    image[root + 33:root + 33 + len(name)] = name
    start = sector(21)
    image[start:start + len(config)] = config
    path.write_bytes(image)


def run(root, *commands):
    result = subprocess.run(
        [str(EXE)], cwd=root, text=True, timeout=60, stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        input="\n".join(("device test.img", *commands, "exit", "")),
    )
    assert result.returncode == 0, result.stdout
    return result.stdout


def image_hash(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.digest()


def main():
    with tempfile.TemporaryDirectory(prefix="pfsshell-gameid-") as directory:
        root = Path(directory)
        disk = root / "test.img"
        with disk.open("wb") as stream:
            stream.truncate(2 * 1024**3)
        make_disc(root / "Plain.bin", "SLES_000.49")
        make_disc(root / "Data Track.bin", "SLUS_123.45", stride=2352, header=24, prefix=150)
        make_disc(root / "Mode 1.bin", "SCES_012.34", stride=2352, header=16)
        make_disc(root / "POPS Source.bin", "SLPS_012.34", stride=2352, header=24)
        # Only the header size matters to the reader.
        track = root / "POPS Source.bin"
        (root / "POPS Disc.VCD").write_bytes(bytes(1024 * 1024) + track.read_bytes())
        track.unlink()
        (root / "Audio.bin").write_bytes(bytes(2352))
        (root / "Broken.cue").write_text('FILE "Missing.bin" BINARY\n TRACK 01 MODE1/2352\n INDEX 01 00:00:00\n')
        (root / "Offset.cue").write_text(
            'FILE "Data Track.bin" BINARY\n TRACK 01 MODE2/2352\n INDEX 00 00:00:00\n'
            ' INDEX 01 00:02:00\nFILE "Audio.bin" BINARY\n TRACK 02 AUDIO\n INDEX 01 00:00:00\n',
            encoding="utf-8-sig",
        )
        files = sorted(path.name for path in root.iterdir() if path != disk)
        output = run(root, "initialize yes", "mount __net", "mkdir games", "cd games",
                     *(f'put "{name}"' for name in files), "umount")
        assert output.count("PFS_DONE") == len(files), output
        for name in files:
            (root / name).unlink()
        before = image_hash(disk)
        output = run(root, "mount __net", "cd games", 'gameid "Plain.bin"',
                     'gameid "Offset.cue"', 'gameid "Mode 1.bin"', 'gameid "Broken.cue"',
                     'gameid "POPS Disc.VCD"', 'gameid "Audio.bin"', 'gameid "../Plain.bin"', "umount")
        expected = ["SLES_000.49", "SLUS_123.45", "SCES_012.34",
                    "PFS_GAMEID_V1 OPEN_ERROR", "SLPS_012.34",
                    "PFS_GAMEID_V1 NO_ID", "PFS_GAMEID_V1 INVALID_INPUT"]
        replies = []
        for line in output.splitlines():
            reply = line.rsplit("# ", 1)[-1].removeprefix("> ").strip()
            if "PFS_GAMEID_V1 " in reply or re.fullmatch(r"[A-Z]{4}_\d{3}\.\d{2}", reply):
                replies.append(reply)
        assert replies == expected, output
        report = run(root, "mount __net", "cd games", 'discinfo "Offset.cue"',
                     'discinfo "POPS Disc.VCD"', 'discinfo "Mode 1.bin"',
                     'discinfo "Plain.bin"', 'discinfo "Broken.cue"', "umount")
        records = re.findall(r"PFS_DISCINFO_V1 ([a-f0-9]{4096}) ([a-f0-9]+)", report)
        assert len(records) == 4 and "PFS_DISCINFO_V1 OPEN_ERROR" in report
        for (pvd, cnf), serial in zip(records, (expected[1], expected[4], expected[2], expected[0])):
            assert bytes.fromhex(pvd).startswith(b"\x01CD001")
            assert serial.encode() in bytes.fromhex(cnf) and b"VER = 1.05" in bytes.fromhex(cnf)
        print("PASS: discinfo CUE with pregap, VCD, Mode 1 and ISO, missing track")
        assert list(root.iterdir()) == [disk]
        assert image_hash(disk) == before, "Disk image changed during the read-only test"
        print("PASS:", ", ".join(replies))
        print("PASS: no files extracted and PFS image unchanged")


if __name__ == "__main__":
    main()

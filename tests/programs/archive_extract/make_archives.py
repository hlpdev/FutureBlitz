"""Makes the archives that archive_extract.fb extracts, through Python's tarfile and zipfile: a
gzip'd tar and a zip of a tool with an executable, a library and its symbolic link, a link to a
folder, a hard link, and modes, a tar of two names that differ only in case, a tar of a folder no
one may write, and archives whose names or links leave the folder they're extracted into.

    python make_archives.py

data.fb, of their bytes, goes beside this file.
"""

import gzip
import io
import stat
import tarfile
import zipfile
from pathlib import Path

HERE = Path(__file__).resolve().parent


def tar_of(entries, compress=False):
    """A tar of (name, kind, mode, data or target) entries, kind "file", "folder", "link", or
    "hard", owned by root at 1970's start."""
    out = io.BytesIO()
    with tarfile.open(fileobj=out, mode="w", format=tarfile.PAX_FORMAT) as tar:
        for name, kind, mode, data in entries:
            info = tarfile.TarInfo(name)
            info.mode = mode
            info.mtime = 0
            if kind == "folder":
                info.type = tarfile.DIRTYPE
                tar.addfile(info)
            elif kind == "link":
                info.type = tarfile.SYMTYPE
                info.linkname = data
                tar.addfile(info)
            elif kind == "hard":
                info.type = tarfile.LNKTYPE
                info.linkname = data
                tar.addfile(info)
            else:
                info.size = len(data)
                tar.addfile(info, io.BytesIO(data))
    data = out.getvalue()
    return gzip.compress(data, mtime=0) if compress else data


def zip_of(entries):
    """A zip of (name, kind, mode, data or target) entries, kind "file", "folder", or "link", made
    on Unix."""
    out = io.BytesIO()
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as archive:
        for name, kind, mode, data in entries:
            info = zipfile.ZipInfo(name + ("/" if kind == "folder" else ""), (1980, 1, 1, 0, 0, 0))
            info.create_system = 3
            if kind == "folder":
                info.external_attr = ((stat.S_IFDIR | mode) << 16) | 0x10
                archive.writestr(info, b"")
            elif kind == "link":
                info.external_attr = (stat.S_IFLNK | mode) << 16
                archive.writestr(info, data.encode())
            else:
                info.external_attr = (stat.S_IFREG | mode) << 16
                info.compress_type = zipfile.ZIP_DEFLATED
                archive.writestr(info, data)
    return out.getvalue()


TOOL = [
    ("tool", "folder", 0o755, b""),
    ("tool/bin/slangc", "file", 0o755, b"slangc\n"),
    ("tool/bin/setuid", "file", 0o4755, b"setuid\n"),
    ("tool/lib/libslang.so.1", "file", 0o644, b"library\n"),
    ("tool/lib/read-only.txt", "file", 0o444, b"read only\n"),
    ("tool/lib/libslang.so", "link", 0o777, "libslang.so.1"),
    ("tool/bin/lib", "link", 0o777, "../lib"),
    ("tool/copy.so", "hard", 0o644, "tool/lib/libslang.so.1"),
    ("./tool/notes.txt", "file", 0o600, b"notes\n"),
    ("tool/private", "folder", 0o700, b""),
]

ZIP_TOOL = [
    ("tool/data", "folder", 0o755, b""),
    ("tool/bin/slangc", "file", 0o755, b"slangc\n"),
    ("tool/lib/libslang.so.1", "file", 0o644, b"library\n"),
    ("tool/lib/libslang.so", "link", 0o777, "libslang.so.1"),
]

BAD_TARS = {
    "Parent": [("../evil.txt", "file", 0o644, b"evil\n")],
    "Rooted": [("/evil.txt", "file", 0o644, b"evil\n")],
    "Inner": [("a/../../evil.txt", "file", 0o644, b"evil\n")],
    "Drive": [("C:/evil.txt", "file", 0o644, b"evil\n")],
    "Backslash": [("a\\..\\..\\evil.txt", "file", 0o644, b"evil\n")],
    "LinkUp": [("ok.txt", "file", 0o644, b"ok\n"), ("up", "link", 0o777, "../outside")],
    "LinkRooted": [("etc", "link", 0o777, "/etc")],
    "LinkThroughLink": [("here", "link", 0o777, "."), ("here/up", "link", 0o777, "..")],
    "FileThroughLink": [("sub", "folder", 0o755, b""), ("l", "link", 0o777, "sub"),
                        ("l/x.txt", "file", 0o644, b"x\n")],
    "TargetThroughLink": [("b", "link", 0o777, "."), ("c", "link", 0o777, "b/..")],
    "HardUp": [("h", "hard", 0o644, "../outside.txt")],
    "HardMissing": [("h", "hard", 0o644, "nothing.txt")],
}

SEALED = [
    ("sealed", "folder", 0o555, b""),
    ("sealed/inside.txt", "file", 0o644, b"inside\n"),
]

CASES = [
    ("Make.txt", "file", 0o644, b"upper\n"),
    ("make.txt", "file", 0o644, b"lower\n"),
]

BAD_ZIPS = {
    "Parent": [("../evil.txt", "file", 0o644, b"evil\n")],
    "LinkUp": [("up", "link", 0o777, "../../outside")],
}


def literal(name, data):
    lines = [f"// {name}, {len(data)} bytes.", f"Public Function {name}(): UInt8[]",
             "    Return ["]
    for at in range(0, len(data), 14):
        lines.append("        " + ", ".join(f"0x{b:02x}" for b in data[at:at + 14]) + ",")
    lines += ["    ]", "End Function", ""]
    return lines


def main():
    made = {"ToolTarGz": tar_of(TOOL, compress=True), "ToolZip": zip_of(ZIP_TOOL),
            "CasesTar": tar_of(CASES, compress=True), "SealedTar": tar_of(SEALED, compress=True)}
    for name, entries in BAD_TARS.items():
        made[f"Bad{name}Tar"] = tar_of(entries, compress=True)
    for name, entries in BAD_ZIPS.items():
        made[f"Bad{name}Zip"] = zip_of(entries)
    lines = ["// The bytes of the archives make_archives.py made, as array literals.", ""]
    for name, data in made.items():
        lines += literal(name, data)
    (HERE / "data.fb").write_text("\n".join(lines).rstrip("\n") + "\n", encoding="utf-8",
                                  newline="\n")


if __name__ == "__main__":
    main()

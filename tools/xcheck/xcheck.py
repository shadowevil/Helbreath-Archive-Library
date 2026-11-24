#!/usr/bin/env python
"""Cross-validation harness for the two .hba implementations (HBA-0004, HBA-0023).

Drives the built hbacli (C++, hb::hba) and hbacs (C#, Hba.Core) over a fixed matrix, and
fails on any disagreement between them, or between either one and the expected content:

  matrix   write with each CLI (clear, trained dictionary, encrypted, encrypted +
           dictionary), then read with both: verify, list, stats, inspect, extract (sha256).
           The inputs include image, spritesheet and audio entries (default meta)
  mutate   add / remove with the other CLI, then move / compact (hbacli only), re-read
           with both after every step
  damage   on clear, dictionary, encrypted and spanned archives: two corrupt entries (one
           stored raw, one zstd), damaged header fields, truncations, and for spanned sets a
           short or missing sidecar. Both CLIs must reject them with the same bad entries,
           name the entry or say "corrupt" in the error, keep every metadata command
           working on corrupt entries, and stay under a memory ceiling (--damage-mem-mb)
  keys     encrypted archives with no key, a wrong key and a short keyfile
  spanned  split / re-split / join with both CLIs; every mutation keeps a spanned set
           spanned at its cap (spec sect. 8, HBA-0027)
  finish   interrupted spanned saves, built as mixed sets, finished with finish-save by
           each CLI; the refusals (no-tmp, current-set-verifies, candidates-invalid,
           key-required) change nothing (spec sect. 8, HBA-0028)
  golden   the committed archives in tools/xcheck/golden/, written once by each CLI, must
           still read back exactly (guards the readers against drift)
  selftest hbacli selftest (Debug builds only; Release has no selftest)
  real     optional (--real): real archives, copied to scratch first, read by both CLIs
  rules    hand-built archives (tools/xcheck/forge.py, resealed with the pure-Python XXH3 in
           xxh3.py): header and record validation, entry paths, add/move path refusals (spec
           sect. 6, 10, HBA-0018/0021/0065)
  zstdframe  a zstd frame with no declared content size: read when raw_size is exact, refused
           with "zstd decode failed" when it is off by one (HBA-0031)
  shared   two records sharing one blob: read, kept by compact and move (HBA-0052)
  standing a standing ".tmp" beside a save (HBA-0051)
  cap      a set that records part_size_bytes 0 (HBA-0042); the minimum part size both CLIs
           report (HBA-0062); the largest volume in split and stats
  wrongkey every command on both CLIs refuses a wrong key with "wrong key for <archive>"
  cross    each CLI reads what the other wrote after compact --recompress --level 3 and split
  late     a standing p4.tmp past a gap (no p3) refuses a save needing >= 4 sidecars; the device
           names "CON .txt" and "nul .x" are invalid paths (spec sect. 6, 8)
  whiteout whiteout records (spec sect. 5, 10): both CLIs write and read them, version_minor 1/0,
           forged type 5 and malformed records refused; the mount stack (sect. 13): stack list /
           stack find over a spanned base, a patch and an encrypted mod (HBA-0072)

Entry-level lies under a valid trailer hash (a forged stored_size or raw_size, paths, flags)
are built by forge.py, which reseals the trailer with XXH3-128 (HBA-0023 gap closed).

Usage:
  python tools/xcheck/xcheck.py [--config Debug|Release] [--real <a.hba> ...]
                                [--only matrix,mutate,damage,keys,spanned,finish,golden,selftest,real,
                                        rules,zstdframe,shared,standing,cap,wrongkey,cross,late,whiteout]
                                [--hbacli <exe>] [--hbacs <exe>] [--keep]
                                [--scratch <dir>] [--verbose]
  python tools/xcheck/xcheck.py --regen-golden [--regen-all] [--config Release]

Exit status: 0 when every check passes, 1 when any fails, 2 on a usage or setup error.
Output is ASCII. Scratch goes to working/.claude-working/pm/xcheck-<config>/ unless
--scratch names another folder under working/.claude-working/; it must not exist yet, and
it is removed at the end unless --keep is given.
"""

import argparse
import hashlib
import json
import os
import random
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import forge  # noqa: E402  (hand-built archives, tools/xcheck/forge.py)

REPO = Path(__file__).resolve().parents[2]
GOLDEN = REPO / "tools" / "xcheck" / "golden"
SCRATCH_PARENT = REPO / "working" / ".claude-working"
SCRATCH_MARKER = ".xcheck-scratch"

HEADER_SIZE = 128
FOOTER_SIZE = 32
ENTRY_SIZE = 80
FLAG_ZSTD = 0x1

VARIANTS = [
    # name, encrypted, trained dictionary
    ("clear", False, False),
    ("dict", False, True),
    ("enc", True, False),
    ("enc-dict", True, True),
]
GOLDEN_VARIANTS = ["clear", "dict", "enc", "spanned"]
SECTIONS = ["matrix", "mutate", "damage", "keys", "spanned", "finish", "golden", "selftest", "real",
            "rules", "zstdframe", "shared", "standing", "cap", "wrongkey", "cross", "late", "whiteout"]

# Spanned sets. A save reserves exactly the room the directory needs in the primary (HBA-0062), so
# a cap only has to hold the directory plus one blob. The spanned sections add three incompressible
# 600 KB entries (make_span_extra) to about 250 KB of other data: at SPAN_PART (1.1 MB) each big
# entry fills a volume of its own (primary plus 2-3 sidecars, room for a trained dictionary in the
# directory); at SPAN_PART_OTHER two fit in a volume and the set needs one sidecar. The golden
# spanned archives use the plain inputs (about 34 KB of data) at GOLDEN_SPAN_PART, which leaves
# one small sidecar.
SPAN_PART = 1100000
SPAN_PART_OTHER = 1700000
GOLDEN_SPAN_PART = 1064960

# Words an error about a damaged file must contain one of (it names the damage, not a crash).
CORRUPT_WORDS = ("corrupt", "truncat", "incomplete", "too small", "missing", "wrong size")
KEY_WORDS = ("key",)
HINT = "finish-save"
FINISH_REASONS = ("no-tmp", "current-set-verifies", "candidates-invalid", "key-required")


def ascii_text(value, limit=300):
    text = str(value).encode("ascii", "replace").decode("ascii")
    text = " ".join(text.split())
    return text if len(text) <= limit else text[:limit] + "..."


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def file_hashes(folder):
    """{name: sha256} of every file in `folder` (a set, its sidecars and any .tmp)."""
    return {p.name: sha256(p.read_bytes()) for p in sorted(folder.iterdir()) if p.is_file()}


# --- inputs ------------------------------------------------------------------------------


def make_inputs(seed=4101):
    """The fixed input set: deterministic, small, and covering the edge cases."""
    rnd = random.Random(seed)
    words = ["sprite", "frame", "pivot", "atlas", "sound", "map", "item", "npc", "guild",
             "castle", "magic", "potion", "sword", "shield", "arrow", "gold"]
    files = {}
    for i in range(40):  # similar small records: what a trained dictionary is for
        rows = []
        for j in range(30):
            rows.append('{"id": %d, "name": "%s_%s", "value": %d}'
                        % (i * 100 + j, rnd.choice(words), rnd.choice(words), rnd.randint(0, 99999)))
        files["data/strings/%02d.json" % i] = ("\n".join(rows) + "\n").encode("ascii")
    config = {"name": "xcheck", "levels": [rnd.randint(1, 22) for _ in range(64)],
              "tags": [rnd.choice(words) for _ in range(64)]}
    files["data/config.json"] = json.dumps(config, indent=2).encode("ascii")
    files["bin/noise.bin"] = rnd.randbytes(16384)  # incompressible: stored raw
    files["bin/pattern.bin"] = bytes(((i * 7) & 0xFF) if (i // 4096) % 2 else 0 for i in range(131072))
    files["data/empty.bin"] = b""
    files["data/one.bin"] = b"\x2a"
    files["data/dup_a.txt"] = b"duplicate payload\n" * 64  # identical content: dedup path
    files["data/dup_b.txt"] = b"duplicate payload\n" * 64
    files["deep/a/b/c.txt"] = b"nested three levels\n" * 10
    files["deep/a/d.txt"] = b"nested two levels\n" * 12
    files["data/remove_me.txt"] = b"removed by the mutation sequence\n" * 8
    return files


# Typed entries (default meta: the CLIs take no geometry), matrix and damage only; the
# golden archives keep the original all-data inputs.
TYPED = {"img/tile.bin": "image", "sheet/walk.bin": "spritesheet", "snd/step.bin": "audio"}


def make_matrix_inputs():
    files = make_inputs()
    rnd = random.Random(7331)
    for path in TYPED:
        files[path] = bytes(rnd.randint(0, 15) for _ in range(6000))
    return files


def make_span_extra():
    """Three incompressible 600 KB entries (stored raw) that push a set past one sidecar."""
    rnd = random.Random(9001)
    return {"big/raw_%s.bin" % name: rnd.randbytes(600000) for name in ("a", "b", "c")}


LATER_PATH = "later/one.txt"
LATER_DATA = b"added by the other implementation\n" * 20
REMOVE_PATH = "data/remove_me.txt"
MOVE_FROM, MOVE_TO = "deep", "moved"
DAMAGE_TARGETS = ["bin/noise.bin", "data/config.json"]  # stored raw, zstd
GOOD_PATH, GOOD_DATA = "data/one.bin", b"\x2a"


# --- plumbing ----------------------------------------------------------------------------


class Report:
    def __init__(self, verbose):
        self.verbose = verbose
        self.passed = 0
        self.failed = []
        self.section = ""
        self.peak_mb = 0.0

    def begin(self, section):
        self.section = section
        print("== %s" % section)

    def check(self, name, ok, detail=""):
        if ok:
            self.passed += 1
            if self.verbose:
                print("PASS %s" % ascii_text(name))
        else:
            self.failed.append(name)
            print("FAIL %s%s" % (ascii_text(name), (": " + ascii_text(detail)) if detail else ""))
        return ok


_JOB = None  # keeps the job handle alive for the life of the run


def cap_child_memory(limit_mb):
    """Put this process in a Windows job with a per-process memory cap and kill-on-close.

    Every CLI started afterwards inherits the job, so a reader that misparses a damaged
    file and tries to allocate without bound fails fast instead of exhausting the machine,
    and nothing outlives the harness. Returns False where it is unsupported.
    """
    global _JOB
    if os.name != "nt":
        return False
    import ctypes
    from ctypes import wintypes

    class BasicLimits(ctypes.Structure):
        _fields_ = [("PerProcessUserTimeLimit", ctypes.c_int64), ("PerJobUserTimeLimit", ctypes.c_int64),
                    ("LimitFlags", wintypes.DWORD), ("MinimumWorkingSetSize", ctypes.c_size_t),
                    ("MaximumWorkingSetSize", ctypes.c_size_t), ("ActiveProcessLimit", wintypes.DWORD),
                    ("Affinity", ctypes.c_size_t), ("PriorityClass", wintypes.DWORD),
                    ("SchedulingClass", wintypes.DWORD)]

    class IoCounters(ctypes.Structure):
        _fields_ = [(name, ctypes.c_uint64) for name in
                    ("ReadOps", "WriteOps", "OtherOps", "ReadBytes", "WriteBytes", "OtherBytes")]

    class ExtendedLimits(ctypes.Structure):
        _fields_ = [("Basic", BasicLimits), ("Io", IoCounters), ("ProcessMemoryLimit", ctypes.c_size_t),
                    ("JobMemoryLimit", ctypes.c_size_t), ("PeakProcessMemoryUsed", ctypes.c_size_t),
                    ("PeakJobMemoryUsed", ctypes.c_size_t)]

    limit_process_memory, kill_on_job_close, extended_limit_information = 0x100, 0x2000, 9
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.CreateJobObjectW.restype = wintypes.HANDLE
    kernel32.GetCurrentProcess.restype = wintypes.HANDLE
    job = kernel32.CreateJobObjectW(None, None)
    if not job:
        return False
    info = ExtendedLimits()
    info.Basic.LimitFlags = limit_process_memory | kill_on_job_close
    info.ProcessMemoryLimit = limit_mb * 1024 * 1024
    if not kernel32.SetInformationJobObject(wintypes.HANDLE(job), extended_limit_information,
                                            ctypes.byref(info), ctypes.sizeof(info)):
        return False
    if not kernel32.AssignProcessToJobObject(wintypes.HANDLE(job), wintypes.HANDLE(kernel32.GetCurrentProcess())):
        return False
    _JOB = job
    return True


def peak_working_set_mb(proc):
    """Peak working set of a finished child, in MB, or None where it cannot be read."""
    if os.name != "nt":
        return None
    import ctypes
    from ctypes import wintypes

    class Counters(ctypes.Structure):
        _fields_ = [("cb", wintypes.DWORD), ("PageFaultCount", wintypes.DWORD)] + \
                   [(name, ctypes.c_size_t) for name in
                    ("PeakWorkingSetSize", "WorkingSetSize", "QuotaPeakPagedPoolUsage", "QuotaPagedPoolUsage",
                     "QuotaPeakNonPagedPoolUsage", "QuotaNonPagedPoolUsage", "PagefileUsage",
                     "PeakPagefileUsage")]

    counters = Counters()
    counters.cb = ctypes.sizeof(counters)
    try:
        handle = wintypes.HANDLE(int(proc._handle))
        if not ctypes.windll.kernel32.K32GetProcessMemoryInfo(handle, ctypes.byref(counters), counters.cb):
            return None
    except (AttributeError, OSError, ValueError):
        return None
    return counters.PeakWorkingSetSize / (1024 * 1024)


class Cli:
    def __init__(self, name, exe, report):
        self.name = name
        self.exe = exe
        self.report = report
        self.last_peak_mb = None

    def run(self, *args, key=None):
        cmd = [str(self.exe)] + [str(a) for a in args]
        if key is not None:
            cmd += ["--keyfile", str(key)]
        self.last_peak_mb = None
        try:
            proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        except OSError as error:
            return 127, "", "cannot start %s: %s" % (self.exe, error)
        try:
            out, err = proc.communicate(timeout=300)
        except subprocess.TimeoutExpired:
            proc.kill()  # our own child, started just above
            proc.communicate()
            return 124, "", "timed out after 300 s"
        self.last_peak_mb = peak_working_set_mb(proc)
        if self.last_peak_mb is not None:
            self.report.peak_mb = max(self.report.peak_mb, self.last_peak_mb)
        return proc.returncode, out.decode("utf-8", "replace"), err.decode("utf-8", "replace")

    def json(self, *args, key=None):
        rc, out, err = self.run(*args, "--json", key=key)
        try:
            return rc, json.loads(out), err
        except ValueError:
            return rc, None, (err or out)


def extended(path):
    """`path` in the Windows extended-length form (no MAX_PATH limit); unchanged elsewhere."""
    text = os.path.abspath(str(path))
    return "\\\\?\\" + text if os.name == "nt" and not text.startswith("\\\\?\\") else text


class Scratch:
    """A folder this run creates under working/.claude-working/ and removes at the end."""

    def __init__(self, root):
        root = root.resolve()
        if SCRATCH_PARENT.resolve() not in root.parents:
            raise SystemExit("xcheck: scratch must be under %s" % SCRATCH_PARENT)
        if root.exists():
            raise SystemExit("xcheck: scratch %s already exists; remove it first" % root)
        root.mkdir(parents=True)
        (root / SCRATCH_MARKER).write_bytes(b"xcheck scratch; safe to delete\n")
        self.root = root
        self.counter = 0

    def new_dir(self, name):
        path = self.root / name
        path.mkdir(parents=True, exist_ok=True)
        return path

    def unique(self, folder, suffix):
        self.counter += 1
        return folder / ("%05d%s" % (self.counter, suffix))

    def set_dir(self, section):
        """A fresh folder for one spanned set, named set.hba (+ set.hbapK)."""
        folder = self.unique(self.new_dir(section), "")
        folder.mkdir()
        return folder / "set.hba"

    def remove(self):
        # Only a folder this harness created and marked is removed, file by file.
        if not (self.root / SCRATCH_MARKER).is_file():
            print("xcheck: %s has no scratch marker; left in place" % self.root)
            return
        # The extended-length form, so a deep entry path extracted below the scratch can be removed.
        root = extended(self.root)
        for folder, dirs, files in os.walk(root, topdown=False):
            for name in files:
                os.remove(os.path.join(folder, name))
            for name in dirs:
                os.rmdir(os.path.join(folder, name))
        os.rmdir(root)


def tool_paths(config):
    cli = REPO / "build" / "bin" / "x64" / config.lower() / "hbacli.exe"
    cs = REPO / "projects" / "hbatool" / "Hba.Cli" / "bin" / config / "net8.0" / "hbacs.exe"
    return cli, cs


# --- the bytes (spec sect. 2, 4, 10, 11) ---------------------------------------------------


def sidecar(primary, k):
    return Path("%sp%d" % (primary, k))


def sidecars_of(primary):
    """The sidecar files present next to `primary`, in order (name.hbap1, name.hbap2, ...)."""
    found, k = [], 1
    while sidecar(primary, k).is_file():
        found.append(sidecar(primary, k))
        k += 1
    return found


def copy_set(source, target):
    shutil.copyfile(source, target)
    for k, part in enumerate(sidecars_of(source), start=1):
        shutil.copyfile(part, sidecar(target, k))


def parts_table(data):
    """(part_size, [sidecar_len]) of a primary, or None for a single-file archive."""
    parts_len, = struct.unpack_from("<I", data, len(data) - 8)
    if parts_len == 0:
        return None
    start = len(data) - FOOTER_SIZE - parts_len
    _, count, part_size = struct.unpack_from("<HHI", data, start)
    lens = list(struct.unpack_from("<%dQ" % count, data, start + 8))
    return part_size, lens


def parse_index(data):
    """[(path, data_offset, stored_size, flags)] from a primary, per spec sect. 2/4."""
    pathblob_offset, = struct.unpack_from("<Q", data, 80)
    index_offset, = struct.unpack_from("<Q", data, 96)
    count, = struct.unpack_from("<I", data, 120)
    rows = []
    for i in range(count):
        rec = index_offset + i * ENTRY_SIZE
        data_offset, stored = struct.unpack_from("<QQ", data, rec + 24)
        path_offset, path_length = struct.unpack_from("<IH", data, rec + 48)
        flags, = struct.unpack_from("<H", data, rec + 56)
        start = pathblob_offset + path_offset
        path = data[start:start + path_length].decode("utf-8")
        rows.append((path, data_offset, stored, flags))
    return rows


def locate(primary, logical):
    """(file, physical offset) of a logical data offset in a single file or spanned set."""
    data = primary.read_bytes()
    data_offset, = struct.unpack_from("<Q", data, 32)
    trailer_offset, = struct.unpack_from("<Q", data, len(data) - FOOTER_SIZE)
    end0 = trailer_offset
    if logical < end0:
        return primary, logical
    table = parts_table(data)
    rest = logical - end0
    for k, length in enumerate(table[1] if table else [], start=1):
        if rest < length:
            return sidecar(primary, k), rest
        rest -= length
    raise ValueError("logical offset %d lies outside the set" % logical)


def flip_in_file(path, offset):
    data = bytearray(path.read_bytes())
    data[offset] ^= 0x5A
    path.write_bytes(bytes(data))


# --- building and reading ----------------------------------------------------------------


def write_inputs(scratch, files):
    folder = scratch.new_dir("inputs")
    on_disk = {}
    for path, data in files.items():
        target = scratch.unique(folder, ".bin")
        target.write_bytes(data)
        on_disk[path] = target
    return on_disk


def build(report, label, writer, archive, inputs, encrypted, trained, key):
    args = ["create", archive] + (["--encrypt"] if encrypted else [])
    rc, out, err = writer.run(*args, key=key if encrypted else None)
    if not report.check("%s: %s create" % (label, writer.name), rc == 0, err or out):
        return False
    for path, source in inputs.items():
        rc, out, err = writer.run("add", archive, path, source, "--type", TYPED.get(path, "data"),
                                  key=key if encrypted else None)
        if not report.check("%s: %s add %s" % (label, writer.name, path), rc == 0, err or out):
            return False
    if trained:
        rc, out, err = writer.run("train-dict", archive, key=key if encrypted else None)
        if not report.check("%s: %s train-dict" % (label, writer.name), rc == 0, err or out):
            return False
    return True


def split(report, label, tool, archive, part_size, key=None):
    rc, out, err = tool.run("split", archive, "--part-size", part_size, key=key)
    return report.check("%s: %s split --part-size %d" % (label, tool.name, part_size), rc == 0, err or out)


def check_spanned(report, label, archive, cap):
    """The set is spanned, every sidecar is within the cap, and the parts table agrees."""
    parts = sidecars_of(archive)
    table = parts_table(archive.read_bytes())
    report.check("%s: still spanned" % label, table is not None and len(parts) >= 1,
                 "%d sidecars, parts table %s" % (len(parts), table))
    if table is None:
        return
    report.check("%s: parts table cap is %d" % (label, cap), table[0] == cap, "cap %d" % table[0])
    report.check("%s: sidecars match the parts table" % label,
                 [p.stat().st_size for p in parts] == table[1] and not sidecar(archive, len(parts) + 1).exists(),
                 "files %s, table %s" % ([p.stat().st_size for p in parts], table[1]))
    too_big = ["%s %d" % (p.name, p.stat().st_size) for p in parts if p.stat().st_size > cap]
    report.check("%s: every sidecar within the cap" % label, not too_big, "over the cap: %s" % too_big)


def rows_by_path(rows):
    return {row.get("path"): row for row in rows} if isinstance(rows, list) else None


def read_both(report, label, archive, model, key, clis, scratch, full=True):
    """Both CLIs read `archive`; their answers must agree with each other and with `model`.

    `model` maps path -> expected raw bytes; None means 'unknown, compare the CLIs only'.
    With full=False, hbacs extracts a sample of entries instead of all of them.
    """
    cli, cs = clis
    lists = {}
    for reader in clis:
        rc, doc, err = reader.json("verify", archive, key=key)
        report.check("%s: %s verify" % (label, reader.name),
                     rc == 0 and isinstance(doc, dict) and doc.get("ok") is True,
                     "exit %d, %s" % (rc, err or doc))
        rc, rows, err = reader.json("list", archive, key=key)
        lists[reader.name] = rows_by_path(rows)
        report.check("%s: %s list" % (label, reader.name), rc == 0 and lists[reader.name] is not None,
                     "exit %d, %s" % (rc, err))
    a, b = lists[cli.name], lists[cs.name]
    if a is None or b is None:
        return
    report.check("%s: list rows agree" % label, a == b,
                 "only in one: %s; differing: %s" % (sorted(set(a) ^ set(b)),
                                                     sorted(p for p in set(a) & set(b) if a[p] != b[p])[:5]))
    if model is not None:
        report.check("%s: list matches expected paths" % label, set(a) == set(model),
                     "missing %s, extra %s" % (sorted(set(model) - set(a))[:5], sorted(set(a) - set(model))[:5]))
        wrong = [p for p in a if p in model and a[p].get("raw") != len(model[p])]
        report.check("%s: list raw sizes" % label, not wrong, "wrong raw size: %s" % wrong[:5])

    stats = {}
    for reader in clis:
        rc, doc, err = reader.json("stats", archive, key=key)
        stats[reader.name] = doc if rc == 0 else None
        report.check("%s: %s stats" % (label, reader.name), rc == 0 and doc is not None, err)
    if stats[cli.name] is not None and stats[cs.name] is not None:
        report.check("%s: stats agree" % label, stats[cli.name] == stats[cs.name],
                     "%s vs %s" % (stats[cli.name], stats[cs.name]))

    typed = [p for p in sorted(a) if p in TYPED]
    for path in sorted(a)[:3] + typed:
        docs = [reader.json("inspect", archive, path, key=key) for reader in clis]
        report.check("%s: inspect %s agrees" % (label, path),
                     docs[0][0] == 0 and docs[1][0] == 0 and docs[0][1] == docs[1][1],
                     "%s vs %s" % (docs[0][1] or docs[0][2], docs[1][1] or docs[1][2]))

    expected = {p: sha256(d) for p, d in model.items()} if model is not None else None
    out_dir = scratch.unique(scratch.new_dir("out"), "")
    rc, out, err = cli.run("extract-all", archive, out_dir, key=key)
    got_cli = {}
    if report.check("%s: hbacli extract-all" % label, rc == 0, err or out):
        for path in a:
            target = out_dir / path
            got_cli[path] = sha256(target.read_bytes()) if target.is_file() else None
    paths = sorted(a) if full else sorted(a)[::max(1, len(a) // 5)]
    got_cs = {}
    for path in paths:
        target = scratch.unique(scratch.new_dir("out"), ".bin")
        rc, out, err = cs.run("extract", archive, path, target, key=key)
        got_cs[path] = sha256(target.read_bytes()) if rc == 0 and target.is_file() else None
    for path in paths:
        want = expected[path] if expected is not None else got_cli.get(path)
        ok = got_cli.get(path) == want and got_cs.get(path) == want and want is not None
        report.check("%s: extract %s" % (label, path), ok,
                     "hbacli %s, hbacs %s, expected %s" % (got_cli.get(path), got_cs.get(path), want))


def expect_failure(report, name, reader, args, key=None, words=(), mem_mb=None):
    """`reader` must exit 1 and say one of `words` (case-insensitive) in its output."""
    rc, out, err = reader.run(*args, key=key)
    text = (err + "\n" + out).lower()
    ok = rc == 1 and (not words or any(w in text for w in words))
    report.check(name, ok, "exit %d, %s" % (rc, err or out))
    if mem_mb is not None and reader.last_peak_mb is not None:
        report.check("%s (peak %.0f MB)" % (name, reader.last_peak_mb), reader.last_peak_mb <= mem_mb,
                     "peak %.0f MB over the %d MB ceiling" % (reader.last_peak_mb, mem_mb))
    return rc, out, err


def blob_map(archive):
    """{path: (entry_flags, stored_size, sha256 of the stored blob)} of a file or spanned set."""
    primary = archive.read_bytes()
    cache = {archive: primary}
    blobs = {}
    for path, offset, stored, flags in parse_index(primary):
        digest = sha256(b"")
        if stored:
            target, physical = locate(archive, offset)
            if target not in cache:
                cache[target] = target.read_bytes()
            digest = sha256(cache[target][physical:physical + stored])
        blobs[path] = (flags, stored, digest)
    return blobs


def moved_path(path):
    if path == MOVE_FROM or path.startswith(MOVE_FROM + "/"):
        return MOVE_TO + path[len(MOVE_FROM):]
    return path


def check_blobs_kept(report, label, before, after, moved, encrypted):
    """Spec sect. 8, "Unchanged entries": a save copies the stored blob of every entry it
    did not change. With `moved`, paths were renamed; an encrypted moved entry is encrypted
    again (new bytes, same flags and size), everything else keeps its exact bytes."""
    changed, not_refreshed = [], []
    for old_path, (flags, stored, digest) in before.items():
        new_path = moved_path(old_path) if moved else old_path
        if new_path not in after:
            continue  # removed by this step
        now = after[new_path]
        if encrypted and moved and new_path != old_path and stored:
            if now[:2] != (flags, stored):
                changed.append(new_path)
            elif now[2] == digest:
                not_refreshed.append(new_path)
        elif now != (flags, stored, digest):
            changed.append(new_path)
    report.check("%s: unchanged entries keep their stored blobs" % label, not changed,
                 "%d re-encoded, e.g. %s" % (len(changed), changed[:4]))
    if encrypted and moved:
        report.check("%s: moved encrypted entries are encrypted again" % label, not not_refreshed,
                     "same ciphertext under a new path: %s" % not_refreshed[:4])


# --- sections ----------------------------------------------------------------------------


def run_matrix(report, clis, scratch, files, inputs, mutate):
    report.begin("matrix" + (" + mutate" if mutate else ""))
    key_dir = scratch.new_dir("keys")
    for writer in clis:
        other = clis[1] if writer is clis[0] else clis[0]
        for name, encrypted, trained in VARIANTS:
            label = "%s/%s" % (writer.name, name)
            key = None
            if encrypted:
                key = scratch.unique(key_dir, ".key")
                rc, out, err = writer.run("genkey", key)
                if not report.check("%s: genkey" % label, rc == 0, err or out):
                    continue
            archive = scratch.unique(scratch.new_dir("archives"), ".hba")
            if not build(report, label, writer, archive, inputs, encrypted, trained, key):
                continue
            model = dict(files)
            read_both(report, label, archive, model, key, clis, scratch)
            if not mutate:
                continue
            later = scratch.unique(scratch.new_dir("inputs"), ".bin")
            later.write_bytes(LATER_DATA)
            steps = [
                ("%s add" % other.name, other, ["add", archive, LATER_PATH, later, "--type", "data"]),
                ("%s remove" % other.name, other, ["remove", archive, REMOVE_PATH]),
                ("hbacli move", clis[0], ["move", archive, MOVE_FROM, MOVE_TO]),
                ("hbacli compact", clis[0], ["compact", archive]),
            ]
            for index, (step, tool, args) in enumerate(steps):
                before = blob_map(archive)
                rc, out, err = tool.run(*args, key=key)
                if not report.check("%s: %s" % (label, step), rc == 0, err or out):
                    break
                check_blobs_kept(report, "%s after %s" % (label, step), before, blob_map(archive),
                                 step.endswith("move"), encrypted)
                if step.endswith("add"):
                    model[LATER_PATH] = LATER_DATA
                elif step.endswith("remove"):
                    model.pop(REMOVE_PATH, None)
                elif step.endswith("move"):
                    model = {(MOVE_TO + p[len(MOVE_FROM):]) if p == MOVE_FROM or p.startswith(MOVE_FROM + "/") else p: d
                             for p, d in model.items()}
                read_both(report, "%s after %s" % (label, step), archive, model, key, clis, scratch,
                          full=index == len(steps) - 1)


def flip_byte(offset):
    def change(data):
        data[offset] ^= 0x5A
    return change


def add_to_u64(offset, delta):
    def change(data):
        value, = struct.unpack_from("<Q", data, offset)
        struct.pack_into("<Q", data, offset, value + delta)
    return change


# Header damage the trailer hash cannot see (spec sect. 10, header validation).
HEADER_DAMAGE = [
    ("index_offset byte flipped", flip_byte(100)),
    ("data_used off by 16", add_to_u64(40, 16)),
    ("index_offset moved 16 bytes", add_to_u64(96, 16)),  # still inside the trailer
    ("pathblob_offset moved 16 bytes", add_to_u64(80, 16)),
    ("hashtable_offset moved 4 bytes", add_to_u64(112, 4)),
    ("pathblob_size grown by 16", add_to_u64(88, 16)),
]

DAMAGE_VARIANTS = [
    # name, encrypted, trained dictionary, spanned cap (0 = single file)
    ("clear", False, False, 0),
    ("dict", False, True, 0),
    ("enc", True, False, 0),
    ("spanned", False, False, SPAN_PART),
]


def truncations(primary_bytes):
    """(what, new length) cuts of a primary, all of which a reader must refuse."""
    trailer_offset, = struct.unpack_from("<Q", primary_bytes, len(primary_bytes) - FOOTER_SIZE)
    size = len(primary_bytes)
    return [("truncated by 10 bytes", size - 10),
            ("truncated into the trailer", size - FOOTER_SIZE - 1),
            ("truncated to the trailer start", trailer_offset),
            ("truncated to half", size // 2),
            ("truncated to 100 bytes", 100),
            ("empty file", 0)]


def damaged_set(scratch, base):
    """A fresh copy of the set `base` (primary and sidecars) to damage."""
    target = scratch.set_dir("damage")
    copy_set(base, target)
    return target


def damage_targets(base, rows):
    """A stored-raw and a zstd entry to corrupt: preferably ones whose blob lies in a sidecar
    (a spanned set), never a deduplicated blob (it would fail two entries)."""
    def in_sidecar(path):
        offset, stored, _ = rows[path]
        return locate(base, offset + stored // 2)[0] != base
    usable = [p for p in sorted(rows) if not p.startswith("data/dup_") and rows[p][1] >= 64]
    raw = [p for p in usable if rows[p][2] & FLAG_ZSTD == 0]
    packed = [p for p in usable if rows[p][2] & FLAG_ZSTD]
    pick = lambda group, fallback: next((p for p in group if in_sidecar(p)), fallback)
    return [pick(raw, DAMAGE_TARGETS[0]), pick(packed, DAMAGE_TARGETS[1])]


def run_damage(report, clis, scratch, inputs, span_inputs, mem_mb):
    report.begin("damage")
    key_dir = scratch.new_dir("keys")
    for writer in clis:
        for name, encrypted, trained, cap in DAMAGE_VARIANTS:
            label = "%s/damage-%s" % (writer.name, name)
            key = None
            if encrypted:
                key = scratch.unique(key_dir, ".key")
                if not report.check("%s: genkey" % label, writer.run("genkey", key)[0] == 0):
                    continue
            base = scratch.set_dir("archives")
            if not build(report, label, writer, base, span_inputs if cap else inputs, encrypted, trained, key):
                continue
            if cap and not split(report, label, writer, base, cap, key):
                continue
            rows = {path: (offset, stored, flags) for path, offset, stored, flags in parse_index(base.read_bytes())}
            targets = damage_targets(base, rows) if cap else list(DAMAGE_TARGETS)
            report.check("%s: targets %s are stored raw and zstd" % (label, targets),
                         rows[targets[0]][2] & FLAG_ZSTD == 0 and rows[targets[1]][2] & FLAG_ZSTD,
                         "flags %s" % [rows[p][2] for p in targets])

            # Two corrupt entries: one stored raw, one zstd-compressed (in a sidecar when spanned).
            bad = damaged_set(scratch, base)
            where = []
            for path in targets:
                offset, stored, _ = rows[path]
                target_file, physical = locate(bad, offset + stored // 2)
                flip_in_file(target_file, physical)
                where.append(target_file.name.replace("set.", ""))
            if cap:
                report.check("%s: a corrupt entry lies in a sidecar" % label, any(w != "hba" for w in where),
                             "damaged %s" % where)
            docs = {}
            for reader in clis:
                rc, doc, err = reader.json("verify", bad, key=key)
                mismatched = sorted(doc.get("mismatched", [])) if isinstance(doc, dict) else None
                report.check("%s: %s verify rejects 2 corrupt entries" % (label, reader.name),
                             rc == 1 and mismatched == sorted(targets),
                             "exit %d, mismatched %s, %s" % (rc, mismatched, err))
                rc, out, err = reader.run("verify", bad, key=key)
                text = err + out
                report.check("%s: %s verify names both corrupt entries" % (label, reader.name),
                             rc == 1 and all(p in text for p in targets), ascii_text(text))
                for path in targets:
                    target = scratch.unique(scratch.new_dir("out"), ".bin")
                    rc, out, err = reader.run("extract", bad, path, target, key=key)
                    report.check("%s: %s extract of corrupt %s fails, names it, writes nothing"
                                 % (label, reader.name, path),
                                 rc == 1 and not target.exists() and path in (err + out),
                                 "exit %d, file %s, %s" % (rc, target.exists(), err or out))
                target = scratch.unique(scratch.new_dir("out"), ".bin")
                rc, out, err = reader.run("extract", bad, GOOD_PATH, target, key=key)
                report.check("%s: %s extract of a good entry from the damaged set" % (label, reader.name),
                             rc == 0 and target.is_file() and target.read_bytes() == GOOD_DATA, err or out)

                # Metadata never decodes payloads: identical on the damaged and the intact set.
                for command in ("list", "stats"):
                    got = reader.json(command, bad, key=key)
                    peak = reader.last_peak_mb
                    want = reader.json(command, base, key=key)
                    docs[(reader.name, command)] = got[1]
                    report.check("%s: %s %s unchanged by corrupt entries" % (label, reader.name, command),
                                 got[0] == 0 and got[1] is not None and got[1] == want[1],
                                 "exit %d, %s" % (got[0], got[2]))
                    if peak is not None:
                        report.check("%s: %s %s on the damaged set peaks at %.0f MB" % (label, reader.name, command, peak),
                                     peak <= mem_mb, "over %d MB" % mem_mb)
                for path in targets:
                    got = reader.json("inspect", bad, path, key=key)
                    want = reader.json("inspect", base, path, key=key)
                    report.check("%s: %s inspect %s unchanged by corruption" % (label, reader.name, path),
                                 got[0] == 0 and got[1] == want[1], "exit %d, %s" % (got[0], got[2]))
                got = reader.run("tree", bad, key=key)
                want = reader.run("tree", base, key=key)
                report.check("%s: %s tree unchanged by corrupt entries" % (label, reader.name),
                             got[0] == 0 and got[1] == want[1], "exit %d, %s" % (got[0], got[2]))
            for command in ("list", "stats"):
                report.check("%s: %s of the damaged set agrees across the CLIs" % (label, command),
                             docs[(clis[0].name, command)] == docs[(clis[1].name, command)])

            # A save refuses to carry a corrupt entry along (spec sect. 8): it fails, names every
            # corrupt entry and changes nothing; removing all of them in one save repairs the set.
            later = scratch.unique(scratch.new_dir("inputs"), ".bin")
            later.write_bytes(LATER_DATA)
            for tool in clis:
                work = damaged_set(scratch, bad)
                before = file_hashes(work.parent)
                attempts = [("add", ["add", work, LATER_PATH, later, "--type", "data"], targets),
                            ("remove of one corrupt entry", ["remove", work, targets[0]], targets[1:])]
                for what, args, must_name in attempts:
                    rc, out, err = tool.run(*args, key=key)
                    report.check("%s: %s %s on a set with corrupt entries is refused and names them"
                                 % (label, tool.name, what),
                                 rc == 1 and all(p in (err + out) for p in must_name), "exit %d, %s" % (rc, err or out))
                    report.check("%s: %s refused %s changed nothing" % (label, tool.name, what),
                                 file_hashes(work.parent) == before, str(sorted(file_hashes(work.parent))))
                rc, out, err = tool.run("remove", work, targets[0], targets[1], key=key)
                report.check("%s: %s remove of both corrupt entries succeeds" % (label, tool.name), rc == 0, err or out)
                for reader in clis:
                    rc, doc, err = reader.json("verify", work, key=key)
                    report.check("%s: %s verify after %s removed the corrupt entries" % (label, reader.name, tool.name),
                                 rc == 0 and isinstance(doc, dict) and doc.get("ok") is True, "exit %d, %s" % (rc, err or doc))

            # Header damage and truncation: every command must refuse the set, and say why.
            cases = []
            for what, change in HEADER_DAMAGE:
                damaged = damaged_set(scratch, base)
                data = bytearray(damaged.read_bytes())
                change(data)
                damaged.write_bytes(bytes(data))
                cases.append(("header: " + what, damaged))
            for what, length in truncations(base.read_bytes()):
                damaged = damaged_set(scratch, base)
                damaged.write_bytes(damaged.read_bytes()[:length])
                cases.append((what, damaged))
            if cap:
                damaged = damaged_set(scratch, base)
                first = sidecar(damaged, 1)
                first.write_bytes(first.read_bytes()[:-16])
                cases.append(("sidecar 1 short by 16 bytes", damaged))
                damaged = damaged_set(scratch, base)
                last = sidecars_of(damaged)[-1]
                os.remove(last)
                cases.append(("last sidecar missing", damaged))
            for what, damaged in cases:
                for reader in clis:
                    for command in ("verify", "list"):
                        expect_failure(report, "%s: %s %s rejects %s" % (label, reader.name, command, what),
                                       reader, [command, damaged], key=key, words=CORRUPT_WORDS, mem_mb=mem_mb)


def run_keys(report, clis, scratch, inputs):
    report.begin("keys")
    key_dir = scratch.new_dir("keys")
    for writer in clis:
        for name, trained in (("enc", False), ("enc-dict", True)):
            label = "%s/keys-%s" % (writer.name, name)
            key, wrong = scratch.unique(key_dir, ".key"), scratch.unique(key_dir, ".key")
            if not (writer.run("genkey", key)[0] == 0 and writer.run("genkey", wrong)[0] == 0):
                report.check("%s: genkey" % label, False)
                continue
            short = scratch.unique(key_dir, ".key")
            short.write_bytes(key.read_bytes()[:31])
            archive = scratch.unique(scratch.new_dir("archives"), ".hba")
            if not build(report, label, writer, archive, inputs, True, trained, key):
                continue
            before = sha256(archive.read_bytes())
            outcomes = {}
            for reader in clis:
                for command in ("list", "verify", "stats"):
                    expect_failure(report, "%s: %s %s without a key fails and says key" % (label, reader.name, command),
                                   reader, [command, archive], words=KEY_WORDS)
                target = scratch.unique(scratch.new_dir("out"), ".bin")
                rc, out, err = reader.run("extract", archive, GOOD_PATH, target)
                report.check("%s: %s extract without a key fails, writes nothing" % (label, reader.name),
                             rc == 1 and not target.exists(), "exit %d, %s" % (rc, err or out))
                expect_failure(report, "%s: %s a 31-byte keyfile is refused" % (label, reader.name),
                               reader, ["list", archive], key=short, words=KEY_WORDS)
                rc, out, err = reader.run("verify", archive, key=wrong)
                report.check("%s: %s verify with a wrong key fails" % (label, reader.name), rc == 1,
                             "exit %d, %s" % (rc, err or out))
                target = scratch.unique(scratch.new_dir("out"), ".bin")
                rc, out, err = reader.run("extract", archive, GOOD_PATH, target, key=wrong)
                report.check("%s: %s extract with a wrong key fails, writes nothing" % (label, reader.name),
                             rc == 1 and not target.exists(), "exit %d, %s" % (rc, err or out))
                for command in ("list", "stats"):
                    outcomes[(reader.name, command)] = reader.run(command, archive, key=wrong)[0]
            for command in ("list", "stats"):
                report.check("%s: %s with a wrong key: both CLIs give the same exit (%s)"
                             % (label, command, [outcomes[(r.name, command)] for r in clis]),
                             outcomes[(clis[0].name, command)] == outcomes[(clis[1].name, command)])
            report.check("%s: failed key attempts left the archive unchanged" % label,
                         sha256(archive.read_bytes()) == before)


def run_spanned(report, clis, scratch, files, inputs):
    report.begin("spanned")
    key_dir = scratch.new_dir("keys")
    for writer in clis:
        other = clis[1] if writer is clis[0] else clis[0]
        for encrypted in (False, True):
            label = "%s/spanned%s" % (writer.name, "-enc" if encrypted else "")
            key = None
            if encrypted:
                key = scratch.unique(key_dir, ".key")
                if not report.check("%s: genkey" % label, writer.run("genkey", key)[0] == 0):
                    continue
            archive = scratch.set_dir("spanned")
            if not build(report, label, writer, archive, inputs, encrypted, False, key):
                continue
            if not split(report, label, writer, archive, SPAN_PART, key):
                continue
            model = dict(files)
            check_spanned(report, label + " after split", archive, SPAN_PART)
            read_both(report, label + " after split", archive, model, key, clis, scratch, full=False)

            later = scratch.unique(scratch.new_dir("inputs"), ".bin")
            later.write_bytes(LATER_DATA)
            steps = [
                ("%s add" % other.name, other, ["add", archive, LATER_PATH, later, "--type", "data"]),
                ("%s remove" % writer.name, writer, ["remove", archive, REMOVE_PATH]),
                ("hbacli move", clis[0], ["move", archive, MOVE_FROM, MOVE_TO]),
                ("hbacli compact", clis[0], ["compact", archive]),
                ("%s train-dict" % other.name, other, ["train-dict", archive]),
            ]
            for step, tool, args in steps:
                before = blob_map(archive)
                rc, out, err = tool.run(*args, key=key)
                if not report.check("%s: %s" % (label, step), rc == 0, err or out):
                    break
                if not step.endswith("train-dict"):  # training may re-encode with the new dictionary
                    check_blobs_kept(report, "%s after %s" % (label, step), before, blob_map(archive),
                                     step.endswith("move"), encrypted)
                if step.endswith("add"):
                    model[LATER_PATH] = LATER_DATA
                elif step.endswith("remove"):
                    model.pop(REMOVE_PATH, None)
                elif step.endswith("move"):
                    model = {(MOVE_TO + p[len(MOVE_FROM):]) if p == MOVE_FROM or p.startswith(MOVE_FROM + "/") else p: d
                             for p, d in model.items()}
                check_spanned(report, "%s after %s" % (label, step), archive, SPAN_PART)
                read_both(report, "%s after %s" % (label, step), archive, model, key, clis, scratch, full=False)

            # Re-split at another cap with the other CLI: the sidecar count changes, strays go.
            count_before = len(sidecars_of(archive))
            before = blob_map(archive)
            if split(report, label, other, archive, SPAN_PART_OTHER, key):
                check_blobs_kept(report, label + " after re-split", before, blob_map(archive), False, encrypted)
                check_spanned(report, label + " after re-split", archive, SPAN_PART_OTHER)
                report.check("%s: re-split changed the sidecar count (%d -> %d)"
                             % (label, count_before, len(sidecars_of(archive))),
                             len(sidecars_of(archive)) < count_before)
                read_both(report, label + " after re-split", archive, model, key, clis, scratch, full=False)
            # Join back into one file.
            if split(report, label, writer, archive, 0, key):
                report.check("%s: joined into one file" % label,
                             parts_table(archive.read_bytes()) is None and not sidecars_of(archive),
                             "sidecars left: %s" % [p.name for p in sidecars_of(archive)])
                read_both(report, label + " after join", archive, model, key, clis, scratch)
            leftovers = [p.name for p in archive.parent.iterdir() if p.name.endswith(".tmp")]
            report.check("%s: no .tmp files left" % label, not leftovers, str(leftovers))


def finish_json(report, label, tool, archive, key=None):
    rc, out, err = tool.run("finish-save", archive, "--json", key=key)
    try:
        doc = json.loads(out)
    except ValueError:
        doc = None
    report.check("%s: %s finish-save --json prints the documented shape" % (label, tool.name),
                 isinstance(doc, dict) and set(doc) == {"ok", "finished", "swapped", "removed", "reason"},
                 "exit %d, %s" % (rc, err or out))
    return rc, doc if isinstance(doc, dict) else {}, err


def make_mixed(scratch, old_set, new_set, section="finish", tmp_primary=False):
    """A set left by a spanned save interrupted after its primary swap (writers swap the
    primary first): the new primary in place, the old sidecars, the new sidecars as .tmp.
    With tmp_primary, the primary is still old and every new file waits as .tmp (a save
    killed before its first swap)."""
    target = scratch.set_dir(section)
    copy_set(old_set, target)
    if tmp_primary:
        shutil.copyfile(new_set, Path(str(target) + ".tmp"))
    else:
        shutil.copyfile(new_set, target)
    for k, part in enumerate(sidecars_of(new_set), start=1):
        shutil.copyfile(part, Path(str(sidecar(target, k)) + ".tmp"))
    return target


def run_finish(report, clis, scratch, files, inputs):
    report.begin("finish")
    key_dir = scratch.new_dir("keys")
    later = scratch.unique(scratch.new_dir("inputs"), ".bin")
    later.write_bytes(LATER_DATA)
    for writer in clis:
        # The old set, and the new set one add later (still spanned, other sidecar contents).
        old = scratch.set_dir("finish-src")
        if not (build(report, writer.name + "/finish", writer, old, inputs, False, False, None)
                and split(report, writer.name + "/finish", writer, old, SPAN_PART)):
            continue
        new = scratch.set_dir("finish-src")
        copy_set(old, new)
        if not report.check("%s/finish: add to the new set" % writer.name,
                            writer.run("add", new, LATER_PATH, later, "--type", "data")[0] == 0):
            continue
        new_model = dict(files)
        new_model[LATER_PATH] = LATER_DATA
        new_hashes = file_hashes(new.parent)
        agree = {}
        for finisher in clis:
            label = "%s-broke/%s-finished" % (writer.name, finisher.name)
            mixed = make_mixed(scratch, old, new)
            for reader in clis:
                rc, out, err = reader.run("verify", mixed)
                report.check("%s: %s rejects the mixed set and points at %s" % (label, reader.name, HINT),
                             rc == 1 and HINT in (err + out), "exit %d, %s" % (rc, err or out))
            rc, doc, err = finish_json(report, label, finisher, mixed)
            report.check("%s: finish-save finished" % label,
                         rc == 0 and doc.get("ok") is True and doc.get("finished") is True
                         and doc.get("reason") is None, "exit %d, %s, %s" % (rc, doc, err))
            agree[finisher.name] = (sorted(doc.get("swapped") or []), sorted(doc.get("removed") or []))
            report.check("%s: the finished set is the new set, byte for byte" % label,
                         file_hashes(mixed.parent) == new_hashes,
                         "files %s" % sorted(file_hashes(mixed.parent)))
            read_both(report, label + " finished", mixed, new_model, None, clis, scratch, full=False)

            # Refusals change nothing.
            rc, doc, err = finish_json(report, label + " again", finisher, mixed)
            report.check("%s: a second finish-save refuses with no-tmp" % label,
                         rc == 1 and doc.get("reason") == "no-tmp" and doc.get("finished") is False,
                         "exit %d, %s" % (rc, doc))
            pending = make_mixed(scratch, old, new, tmp_primary=True)
            before = file_hashes(pending.parent)
            rc, doc, err = finish_json(report, label + " pre-swap", finisher, pending)
            report.check("%s: .tmp files of a save killed before its first swap: current-set-verifies" % label,
                         rc == 1 and doc.get("reason") == "current-set-verifies", "exit %d, %s" % (rc, doc))
            report.check("%s: that refusal changed nothing" % label, file_hashes(pending.parent) == before)
            broken = make_mixed(scratch, old, new)
            tmp = Path(str(sidecar(broken, 1)) + ".tmp")
            flip_in_file(tmp, tmp.stat().st_size // 2)
            before = file_hashes(broken.parent)
            rc, doc, err = finish_json(report, label + " corrupt .tmp", finisher, broken)
            report.check("%s: a corrupt .tmp candidate: candidates-invalid" % label,
                         rc == 1 and doc.get("reason") == "candidates-invalid", "exit %d, %s" % (rc, doc))
            report.check("%s: that refusal changed nothing" % label, file_hashes(broken.parent) == before)

            # A roll-forward interrupted after one swap completes when run again.
            partial = make_mixed(scratch, old, new)
            tmp = Path(str(sidecar(partial, 1)) + ".tmp")
            os.replace(tmp, sidecar(partial, 1))
            report.check("%s: the half-swapped fixture still has .tmp files waiting" % label,
                         any(p.name.endswith(".tmp") for p in partial.parent.iterdir()),
                         "sidecars in the new set: %d" % len(sidecars_of(new)))
            rc, doc, err = finish_json(report, label + " re-run", finisher, partial)
            report.check("%s: an interrupted finish-save completes on a re-run" % label,
                         rc == 0 and doc.get("finished") is True and file_hashes(partial.parent) == new_hashes,
                         "exit %d, %s" % (rc, doc))
        report.check("%s-broke: both CLIs swapped and removed the same files" % writer.name,
                     len(agree) == 2 and agree[clis[0].name] == agree[clis[1].name], str(agree))

        # Encrypted: the key is required to verify the candidates.
        key = scratch.unique(key_dir, ".key")
        if not report.check("%s/finish-enc: genkey" % writer.name, writer.run("genkey", key)[0] == 0):
            continue
        old_enc = scratch.set_dir("finish-src")
        if not (build(report, writer.name + "/finish-enc", writer, old_enc, inputs, True, False, key)
                and split(report, writer.name + "/finish-enc", writer, old_enc, SPAN_PART, key)):
            continue
        new_enc = scratch.set_dir("finish-src")
        copy_set(old_enc, new_enc)
        if not report.check("%s/finish-enc: add to the new set" % writer.name,
                            writer.run("add", new_enc, LATER_PATH, later, "--type", "data", key=key)[0] == 0):
            continue
        for finisher in clis:
            label = "%s-broke/%s-finished enc" % (writer.name, finisher.name)
            mixed = make_mixed(scratch, old_enc, new_enc)
            before = file_hashes(mixed.parent)
            rc, doc, err = finish_json(report, label + " no key", finisher, mixed)
            report.check("%s: without the key: key-required" % label,
                         rc == 1 and doc.get("reason") == "key-required", "exit %d, %s" % (rc, doc))
            report.check("%s: that refusal changed nothing" % label, file_hashes(mixed.parent) == before)
            rc, doc, err = finish_json(report, label, finisher, mixed, key=key)
            report.check("%s: with the key it finishes" % label,
                         rc == 0 and doc.get("finished") is True
                         and file_hashes(mixed.parent) == file_hashes(new_enc.parent), "exit %d, %s" % (rc, doc))


def run_golden(report, clis, scratch):
    report.begin("golden")
    manifest_path = GOLDEN / "manifest.json"
    if not report.check("golden: manifest present", manifest_path.is_file(), str(manifest_path)):
        return
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    key = GOLDEN / manifest["key"]
    for name, info in sorted(manifest["archives"].items()):
        archive = scratch.set_dir("golden")
        shutil.copyfile(GOLDEN / name, archive)
        for k in range(1, info.get("sidecars", 0) + 1):
            shutil.copyfile(sidecar(GOLDEN / name, k), sidecar(archive, k))
        use_key = key if info["encrypted"] else None
        model_hashes = manifest["inputs"]
        cli, cs = clis
        for reader in clis:
            rc, rows, err = reader.json("list", archive, key=use_key)
            report.check("golden %s: %s list matches the recorded rows" % (name, reader.name),
                         rc == 0 and rows == info["rows"], "exit %d, %s" % (rc, err))
            rc, doc, err = reader.json("verify", archive, key=use_key)
            report.check("golden %s: %s verify" % (name, reader.name),
                         rc == 0 and isinstance(doc, dict) and doc.get("ok") is True, err)
        out_dir = scratch.unique(scratch.new_dir("out"), "")
        rc, out, err = cli.run("extract-all", archive, out_dir, key=use_key)
        report.check("golden %s: hbacli extract-all" % name, rc == 0, err or out)
        for path, want in sorted(model_hashes.items()):
            target = out_dir / path
            got_cli = sha256(target.read_bytes()) if target.is_file() else None
            target = scratch.unique(scratch.new_dir("out"), ".bin")
            rc, out, err = cs.run("extract", archive, path, target, key=use_key)
            got_cs = sha256(target.read_bytes()) if rc == 0 and target.is_file() else None
            report.check("golden %s: extract %s" % (name, path), got_cli == want and got_cs == want,
                         "hbacli %s, hbacs %s, expected %s" % (got_cli, got_cs, want))


def run_selftest(report, clis, config):
    report.begin("selftest")
    if config != "Debug":
        print("selftest: skipped (hbacli selftest exists in Debug builds only)")
        return
    rc, out, err = clis[0].run("selftest")
    report.check("hbacli selftest", rc == 0 and "selftest PASS" in out, ascii_text(err or out[-300:]))


def run_real(report, clis, scratch, archives):
    report.begin("real")
    for source in archives:
        source = Path(source).resolve()
        folder = scratch.unique(scratch.new_dir("real"), "")
        folder.mkdir()
        copy = folder / source.name
        copy_set(source, copy)
        read_both(report, "real %s (%d sidecars)" % (source.name, len(sidecars_of(copy))), copy, None, None,
                  clis, scratch)


def regen_golden(clis, scratch, regen_all):
    """Writes the golden archives missing from the manifest (all of them with regen_all)."""
    files = make_inputs()
    inputs = write_inputs(scratch, files)
    GOLDEN.mkdir(parents=True, exist_ok=True)
    key = GOLDEN / "test.key"
    if not key.is_file():
        rc, out, err = clis[0].run("genkey", key)
        if rc != 0:
            raise SystemExit("xcheck: genkey failed: %s" % ascii_text(err or out))
    manifest_path = GOLDEN / "manifest.json"
    manifest = json.loads(manifest_path.read_text(encoding="utf-8")) if manifest_path.is_file() else None
    inputs_hashes = {p: sha256(d) for p, d in sorted(files.items())}
    if manifest is None or regen_all:
        manifest = {"note": "Written by tools/xcheck/xcheck.py --regen-golden. test.key is a public test key "
                            "for these fixtures only.",
                    "key": key.name, "inputs": inputs_hashes, "archives": {}}
    elif manifest["inputs"] != inputs_hashes:
        raise SystemExit("xcheck: the golden inputs changed; regenerate all with --regen-all, deliberately")
    report = Report(verbose=False)
    for writer in clis:
        for name in GOLDEN_VARIANTS:
            encrypted, trained = name == "enc", name == "dict"
            target = GOLDEN / ("%s-%s.hba" % ("native" if writer is clis[0] else "dotnet", name))
            if target.name in manifest["archives"]:
                continue
            staging = scratch.set_dir("regen")
            if not build(report, "regen %s" % target.name, writer, staging, inputs, encrypted, trained, key):
                raise SystemExit("xcheck: could not build %s" % target.name)
            if name == "spanned" and not split(report, "regen %s" % target.name, writer, staging, GOLDEN_SPAN_PART):
                raise SystemExit("xcheck: could not split %s" % target.name)
            rc, rows, err = writer.json("list", staging, key=key if encrypted else None)
            if rc != 0 or rows is None:
                raise SystemExit("xcheck: list failed on %s: %s" % (target.name, ascii_text(err)))
            parts = sidecars_of(staging)
            if name == "spanned" and not parts:
                raise SystemExit("xcheck: %s came out as one file; lower GOLDEN_SPAN_PART" % target.name)
            shutil.copyfile(staging, target)
            for k, part in enumerate(parts, start=1):
                shutil.copyfile(part, sidecar(target, k))
            manifest["archives"][target.name] = {"writer": writer.name, "encrypted": encrypted,
                                                 "trained_dictionary": trained, "sidecars": len(parts),
                                                 "rows": rows}
            print("wrote %s (%d bytes, %d sidecars)" % (target.relative_to(REPO), target.stat().st_size, len(parts)))
    manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    print("wrote %s" % manifest_path.relative_to(REPO))


# --- backlog wave: hand-built archives and the new spec rules (HBA-0018 .. HBA-0065) ----------


def refuse(report, name, tool, args, key=None, must=()):
    """`tool` must exit 1 and print every string of `must` (case-sensitive) in its output."""
    rc, out, err = tool.run(*args, key=key)
    text = err + "\n" + out
    report.check(name, rc == 1 and all(m in text for m in must),
                 "exit %d, missing %s, got: %s" % (rc, [m for m in must if m not in text], err or out))
    return rc, out, err


def put_forged(scratch, section, data):
    target = scratch.set_dir(section)
    target.write_bytes(bytes(data))
    return target


def fresh_copy(scratch, section, source):
    target = scratch.set_dir(section)
    copy_set(source, target)
    return target


def make_archive(report, label, writer, scratch, files, section, encrypted=False, key=None, trained=False):
    archive = scratch.set_dir(section)
    if not build(report, label, writer, archive, write_inputs(scratch, files), encrypted, trained, key):
        return None
    return archive


def largest_file(primary):
    return max(p.stat().st_size for p in [primary] + sidecars_of(primary))


def tree_hashes(root):
    """{relative path: sha256} of every file below `root` (extended-length paths: deep trees)."""
    base = extended(root)
    found = {}
    for folder, _, names in os.walk(base):
        for name in names:
            full = os.path.join(folder, name)
            with open(full, "rb") as handle:
                found[full[len(base) + 1:].replace("\\", "/")] = sha256(handle.read())
    return found


def rules_files():
    """A small archive for hand-built cases: two compressible entries, two stored raw."""
    rnd = random.Random(5150)
    return {"a/one.txt": b"first compressible entry of the rules base\n" * 40,
            "a/two.bin": rnd.randbytes(400),
            "b/three.txt": b"third entry, also text, a little different\n" * 33,
            "b/four.bin": rnd.randbytes(257)}


def or_flags(f, i, bits):
    f.set_rec(f.recs[i], "entry_flags", f.get_rec(f.recs[i], "entry_flags") | bits)


BAD_PATHS = ["../x", "a/../../x", "C:/x", "a\\b", "a./x", "a/aux.txt", "COM\u00b9",
             "/x", "a//b", "a/./b", "x ", "con", "a/LPT\u00b2.txt", "a/b\x01c"]
DEEP_PATH = "/".join("seg%02d_%s" % (i, "x" * 18) for i in range(9)) + "/leaf.txt"
UNICODE_PATH = "\u00fcn\u00ef/\u65e5\u672c\u8a9e/stra\u00dfe.txt"
VALID_PATHS = [DEEP_PATH, UNICODE_PATH, "res/aux1.txt", "res/COM10", "res/a.b.c", "res/con_x.txt"]


def run_rules(report, clis, scratch):
    report.begin("rules")
    key_dir = scratch.new_dir("keys")
    files = rules_files()
    later = scratch.unique(scratch.new_dir("inputs"), ".bin")
    later.write_bytes(LATER_DATA)
    for writer in clis:
        label = "%s/rules" % writer.name
        base = make_archive(report, label, writer, scratch, files, "rules-base")
        if base is None:
            continue
        raw = base.read_bytes()
        report.check("%s: forge rebuild is byte-identical to the archive" % label,
                     forge.Forge(raw).to_bytes() == raw)

        # 1. Header validation (spec sect. 10).
        def set_flags(f, bits):
            f.set_head("header_flags", f.get_head("header_flags") | bits)

        header_cases = [
            ("encryption_algo 2", lambda f: f.set_head("encryption_algo", 2), ["unsupported encryption_algo 2"]),
            ("encryption_algo 7", lambda f: f.set_head("encryption_algo", 7), ["unsupported encryption_algo 7"]),
            ("kdf_algo 1", lambda f: f.set_head("kdf_algo", 1), ["unsupported kdf_algo 1"]),
            ("header_flags bit 5", lambda f: set_flags(f, 0x20), []),
            ("header_flags bit 15", lambda f: set_flags(f, 0x8000), []),
        ]
        for what, change, extra in header_cases:
            f = forge.Forge(raw)
            change(f)
            target = put_forged(scratch, "rules-header", f.to_bytes())
            for reader in clis:
                for command in ("verify", "list"):
                    refuse(report, "%s: header %s: %s %s refuses" % (label, what, reader.name, command),
                           reader, [command, target], must=["corrupt archive: "] + extra)

        # 1b. An empty encrypted archive opens (header bit1 set, no entries).
        key = scratch.unique(key_dir, ".key")
        enc_ok = report.check("%s: genkey" % label, writer.run("genkey", key)[0] == 0)
        empties = []
        if enc_ok:
            made = scratch.set_dir("rules-empty")
            if report.check("%s: create --encrypt (empty)" % label,
                            writer.run("create", made, "--encrypt", key=key)[0] == 0):
                empties.append(("created empty encrypted", made))
            plain = scratch.set_dir("rules-empty")
            if writer.run("create", plain)[0] == 0:
                f = forge.Forge(plain.read_bytes())
                set_flags(f, 0x2)
                f.set_head("encryption_algo", 1)
                empties.append(("forged empty encrypted", put_forged(scratch, "rules-empty", f.to_bytes())))
        for what, target in empties:
            stats = {}
            for reader in clis:
                rc, rows, err = reader.json("list", target, key=key)
                report.check("%s: %s: %s lists no entries" % (label, what, reader.name),
                             rc == 0 and rows == [], "exit %d, %s, %s" % (rc, rows, err))
                rc, doc, err = reader.json("verify", target, key=key)
                report.check("%s: %s: %s verify" % (label, what, reader.name),
                             rc == 0 and isinstance(doc, dict) and doc.get("ok") is True, "exit %d, %s, %s" % (rc, doc, err))
                rc, doc, err = reader.json("stats", target, key=key)
                stats[reader.name] = doc
                report.check("%s: %s: %s stats" % (label, what, reader.name), rc == 0 and doc is not None, err)
            report.check("%s: %s: stats agree" % (label, what), stats[clis[0].name] == stats[clis[1].name],
                         "%s vs %s" % (stats[clis[0].name], stats[clis[1].name]))

        # 2. Record validation (spec sect. 10).
        f0 = forge.Forge(raw)
        raw_i = f0.index_of("a/two.bin")
        report.check("%s: a/two.bin is stored raw" % label, f0.get_rec(f0.recs[raw_i], "entry_flags") & 1 == 0)
        record_cases = [
            ("path slice outside the path blob",
             lambda f: f.set_rec(f.recs[0], "path_offset", f.get_head("pathblob_size") + 4)),
            ("path slice crosses the end of the path blob",
             lambda f: f.set_rec(f.recs[-1], "path_offset", f.get_head("pathblob_size") - 1)),
            ("meta_offset nonzero with meta_size 0", lambda f: f.set_rec(f.recs[0], "meta_offset", 16)),
            ("meta slice outside the meta region", lambda f: f.set_rec(f.recs[0], "meta_size", 12)),
            ("entry_flags bit 6", lambda f: or_flags(f, 0, 0x40)),
            ("entry_flags bit 15", lambda f: or_flags(f, 0, 0x8000)),
            ("reserved nonzero", lambda f: f.set_rec(f.recs[0], "reserved", 1)),
            ("encrypted record on an unencrypted archive", lambda f: or_flags(f, 0, 0x2)),
            ("raw blob stored_size = raw_size + 1",
             lambda f: f.set_rec(f.recs[raw_i], "stored_size", f.get_rec(f.recs[raw_i], "stored_size") + 1)),
            ("raw blob stored_size = raw_size - 1",
             lambda f: f.set_rec(f.recs[raw_i], "stored_size", f.get_rec(f.recs[raw_i], "stored_size") - 1)),
        ]
        for what, change in record_cases:
            f = forge.Forge(raw)
            change(f)
            target = put_forged(scratch, "rules-record", f.to_bytes())
            for reader in clis:
                for command in ("verify", "list"):
                    refuse(report, "%s: record %s: %s %s refuses" % (label, what, reader.name, command),
                           reader, [command, target], must=["corrupt archive: "])
        if enc_ok:
            enc_base = make_archive(report, label + " enc", writer, scratch, files, "rules-base", True, key)
            if enc_base is not None:
                enc_raw = enc_base.read_bytes()
                report.check("%s: forge rebuild of an encrypted archive is byte-identical" % label,
                             forge.Forge(enc_raw).to_bytes() == enc_raw)
                enc_cases = [
                    ("encrypted record, header_flags bit1 clear",
                     lambda f: f.set_head("header_flags", f.get_head("header_flags") & ~0x2)),
                    ("encrypted record, encryption_algo 0", lambda f: f.set_head("encryption_algo", 0)),
                ]
                for what, change in enc_cases:
                    f = forge.Forge(enc_raw)
                    change(f)
                    target = put_forged(scratch, "rules-record", f.to_bytes())
                    for reader in clis:
                        for command in ("verify", "list"):
                            refuse(report, "%s: record %s: %s %s refuses" % (label, what, reader.name, command),
                                   reader, [command, target], key=key, must=["corrupt archive: "])

        # 3. Entry paths (spec sect. 6): refused at open, refused by add and move, valid ones work.
        for bad in BAD_PATHS:
            f = forge.Forge(raw)
            f.paths[0] = bad.encode("utf-8")
            target = put_forged(scratch, "rules-path", f.to_bytes(relayout=True))
            for reader in clis:
                for command in ("verify", "list"):
                    refuse(report, "%s: stored path %s: %s %s refuses" % (label, ascii(bad), reader.name, command),
                           reader, [command, target], must=["corrupt archive: "])
        for tool in clis:
            work = fresh_copy(scratch, "rules-add", base)
            before = file_hashes(work.parent)
            for bad in BAD_PATHS:
                refuse(report, "%s: %s add of %s is refused" % (label, tool.name, ascii(bad)),
                       tool, ["add", work, bad, later, "--type", "data"], must=["invalid entry path"])
            for target_prefix in ("../zz", "b\\c"):
                refuse(report, "%s: %s move to %s is refused" % (label, tool.name, ascii(target_prefix)),
                       tool, ["move", work, "a", target_prefix], must=["invalid entry path"])
            report.check("%s: %s refused paths changed nothing" % (label, tool.name), file_hashes(work.parent) == before)

        valid = {path: ("valid path entry %d\n" % i).encode("ascii") * 20 for i, path in enumerate(VALID_PATHS)}
        valid["a/one.txt"] = files["a/one.txt"]
        arch = make_archive(report, label + " valid paths", writer, scratch, valid, "rules-valid")
        if arch is not None:
            read_both(report, label + " valid paths", arch, valid, None, clis, scratch)
            want = {p: sha256(d) for p, d in valid.items()}
            trees = {}
            for reader in clis:
                out_dir = scratch.unique(scratch.new_dir("out"), "")
                rc, out, err = reader.run("extract-all", arch, out_dir)
                report.check("%s: %s extract-all of the valid-path archive" % (label, reader.name), rc == 0, err or out)
                trees[reader.name] = tree_hashes(out_dir) if rc == 0 else None
            report.check("%s: both CLIs extract-all the same tree" % label,
                         trees[clis[0].name] == trees[clis[1].name],
                         "only in one: %s" % sorted(set(trees[clis[0].name] or {}) ^ set(trees[clis[1].name] or {}))[:4])
            report.check("%s: the extracted tree matches the entries" % label, trees[clis[0].name] == want,
                         "missing %s" % sorted(set(want) - set(trees[clis[0].name] or {}))[:4])


def raw_zstd_frame(payload):
    """One zstd frame with no declared content size: magic, frame header descriptor 0 (no
    content size, no checksum, not single-segment), window descriptor 0x38 (128 KiB), then one
    last raw block (RFC 8878 sect. 3.1.1)."""
    assert len(payload) < 1 << 17
    return b"\x28\xb5\x2f\xfd" + b"\x00\x38" + (1 | (len(payload) << 3)).to_bytes(3, "little") + payload


def run_zstdframe(report, clis, scratch):
    report.begin("zstdframe")
    payload = (b"zstd raw block frame without a declared content size. " * 8)[:300]
    frame = raw_zstd_frame(payload)
    rnd = random.Random(612)
    files = {"z/a.bin": rnd.randbytes(600), "z/b.txt": b"neighbour entry\n" * 30}
    for writer in clis:
        label = "%s/zstdframe" % writer.name
        base = make_archive(report, label, writer, scratch, files, "zstd-base")
        if base is None:
            continue
        raw = base.read_bytes()
        for what, raw_size in (("raw_size exact", len(payload)), ("raw_size + 1", len(payload) + 1),
                               ("raw_size - 1", len(payload) - 1)):
            f = forge.Forge(raw)
            i = f.index_of("z/a.bin")
            rec = f.recs[i]
            if f.get_rec(rec, "stored_size") < len(frame) or f.get_rec(rec, "entry_flags") & 1:
                report.check("%s: z/a.bin is a raw blob big enough for the frame" % label, False)
                break
            f.patch_data(f.get_rec(rec, "data_offset"), frame)
            f.set_rec(rec, "stored_size", len(frame))
            f.set_rec(rec, "raw_size", raw_size)
            f.set_rec(rec, "entry_flags", 0x1)
            f.set_rec(rec, "content_hash", forge.h128(payload))
            target = put_forged(scratch, "zstd-frame", f.to_bytes())
            for reader in clis:
                name = "%s: %s with a frameless-size zstd blob, %s" % (label, reader.name, what)
                out_file = scratch.unique(scratch.new_dir("out"), ".bin")
                if raw_size == len(payload):
                    rc, doc, err = reader.json("verify", target)
                    report.check(name + ": verify", rc == 0 and isinstance(doc, dict) and doc.get("ok") is True,
                                 "exit %d, %s, %s" % (rc, doc, err))
                    rc, rows, err = reader.json("list", target)
                    sizes = {r.get("path"): r.get("raw") for r in rows} if isinstance(rows, list) else {}
                    report.check(name + ": list", rc == 0 and sizes.get("z/a.bin") == len(payload), "%s %s" % (rc, sizes))
                    rc, out, err = reader.run("extract", target, "z/a.bin", out_file)
                    report.check(name + ": extract", rc == 0 and out_file.is_file()
                                 and out_file.read_bytes() == payload, err or out)
                else:
                    refuse(report, name + ": extract refuses", reader, ["extract", target, "z/a.bin", out_file],
                           must=["zstd decode failed"])
                    report.check(name + ": extract wrote nothing", not out_file.exists())
                    rc, out, err = reader.run("verify", target)
                    report.check(name + ": verify fails and names the entry", rc == 1 and "z/a.bin" in (err + out),
                                 "exit %d, %s" % (rc, err or out))


def run_shared(report, clis, scratch):
    report.begin("shared")
    rnd = random.Random(52)
    words = ["alpha", "beta", "gamma", "delta", "sprite", "tile", "map", "npc"]
    text_a = " ".join(rnd.choice(words) for _ in range(600)).encode("ascii")
    text_b = " ".join(rnd.choice(words) for _ in range(600)).encode("ascii")
    files = {"s/a.txt": text_a, "s/b.txt": text_b, "s/c.bin": rnd.randbytes(500)}
    for writer in clis:
        label = "%s/shared" % writer.name
        base = make_archive(report, label, writer, scratch, files, "shared-base")
        if base is None:
            continue
        f = forge.Forge(base.read_bytes())
        ia, ib = f.index_of("s/a.txt"), f.index_of("s/b.txt")
        for field in ("content_hash", "data_offset", "stored_size", "raw_size", "entry_flags", "nonce", "type"):
            f.set_rec(f.recs[ib], field, f.get_rec(f.recs[ia], field))
        shared = put_forged(scratch, "shared-set", f.to_bytes())
        size0 = shared.stat().st_size
        model = dict(files)
        model["s/b.txt"] = text_a
        rows = {p: o for p, o, _, _ in parse_index(shared.read_bytes())}
        report.check("%s: the forged archive shares one blob" % label, rows["s/a.txt"] == rows["s/b.txt"])
        read_both(report, label + " as forged", shared, model, None, clis, scratch)
        for tool in clis:
            for op in ("compact", "move"):
                work = fresh_copy(scratch, "shared-work", shared)
                rc, out, err = tool.run(*(["compact", work] if op == "compact" else ["move", work, "s", "t"]))
                step = "%s %s" % (tool.name, op)
                if not report.check("%s: %s succeeds" % (label, step), rc == 0, err or out):
                    continue
                after = model if op == "compact" else {("t" + p[1:]): d for p, d in model.items()}
                read_both(report, "%s after %s" % (label, step), work, after, None, clis, scratch)
                offsets = {p: o for p, o, _, _ in parse_index(work.read_bytes())}
                pa, pb = ("s/a.txt", "s/b.txt") if op == "compact" else ("t/a.txt", "t/b.txt")
                report.check("%s: after %s the two records still share one blob" % (label, step),
                             offsets.get(pa) is not None and offsets.get(pa) == offsets.get(pb), str(offsets))
                report.check("%s: after %s the file is not larger (%d -> %d)"
                             % (label, step, size0, work.stat().st_size), work.stat().st_size <= size0)


def run_standing(report, clis, scratch):
    report.begin("standing")
    files = rules_files()
    base = make_archive(report, "standing", clis[0], scratch, files, "standing-base")
    if base is None:
        return
    later = scratch.unique(scratch.new_dir("inputs"), ".bin")
    later.write_bytes(LATER_DATA)
    rows = {p: (o, s, fl) for p, o, s, fl in parse_index(base.read_bytes())}
    victim = rows["a/one.txt"]
    for tool in clis:
        label = "standing/%s" % tool.name
        # A ".tmp" beside a set that verifies is stale: the save succeeds and removes it.
        for op, args in (("move", ["move", None, "a", "z"]), ("compact", ["compact", None]),
                         ("add", ["add", None, LATER_PATH, later, "--type", "data"])):
            work = fresh_copy(scratch, "standing-work", base)
            tmp = Path(str(work) + ".tmp")
            tmp.write_bytes(b"stale tmp of a killed save\n" * 5)
            rc, out, err = tool.run(*[work if a is None else a for a in args])
            report.check("%s: %s over a standing .tmp beside a verifying archive succeeds" % (label, op),
                         rc == 0, err or out)
            report.check("%s: %s removed the standing .tmp" % (label, op), not tmp.exists())
            model = dict(files)
            if op == "move":
                model = {("z" + p[1:]) if p.startswith("a/") else p: d for p, d in model.items()}
            elif op == "add":
                model[LATER_PATH] = LATER_DATA
            read_both(report, "%s after %s over .tmp" % (label, op), work, model, None, clis, scratch)
        # Beside an archive with a corrupt blob the save is refused and nothing changes.
        for op, args in (("move", ["move", None, "a", "z"]), ("compact", ["compact", None]),
                         ("add", ["add", None, LATER_PATH, later, "--type", "data"])):
            work = fresh_copy(scratch, "standing-work", base)
            flip_in_file(work, victim[0] + victim[1] // 2)
            tmp = Path(str(work) + ".tmp")
            tmp.write_bytes(b"maybe the material of an interrupted save\n" * 5)
            before = file_hashes(work.parent)
            refuse(report, "%s: %s beside a corrupt archive and a .tmp is refused" % (label, op), tool,
                   [work if a is None else a for a in args],
                   must=["interrupted save files present", ".tmp", "finish-save"])
            report.check("%s: that %s changed no file" % (label, op), file_hashes(work.parent) == before,
                         str(sorted(file_hashes(work.parent))))


def run_cap(report, clis, scratch):
    report.begin("cap")
    files = rules_files()
    files.update(make_span_extra())
    later = scratch.unique(scratch.new_dir("inputs"), ".bin")
    later.write_bytes(LATER_DATA)
    refusal = "the set records no cap (part_size_bytes 0); give an explicit cap or ask for a single file"
    for writer in clis:
        label = "%s/cap" % writer.name
        base = make_archive(report, label, writer, scratch, files, "cap-base")
        if base is None or not split(report, label, writer, base, SPAN_PART):
            continue
        check_spanned(report, label + " fixture", base, SPAN_PART)

        # Cap 0 (HBA-0042): reads normally, a plain save refuses, an explicit cap or one file works.
        zero = scratch.set_dir("cap-zero")
        copy_set(base, zero)
        zero.write_bytes(forge.set_part_size(base.read_bytes(), 0))
        table = parts_table(zero.read_bytes())
        report.check("%s: the patched parts table records part_size_bytes 0" % label,
                     table is not None and table[0] == 0, str(table))
        read_both(report, label + " cap 0", zero, files, None, clis, scratch, full=False)
        for tool in clis:
            work = fresh_copy(scratch, "cap-zero-work", zero)
            before = file_hashes(work.parent)
            for op, args in (("move", ["move", work, "a", "z"]), ("compact", ["compact", work]),
                             ("add", ["add", work, LATER_PATH, later, "--type", "data"])):
                refuse(report, "%s: %s %s of a cap-0 set is refused" % (label, tool.name, op), tool, args,
                       must=[refusal])
            report.check("%s: %s refused cap-0 saves changed nothing" % (label, tool.name),
                         file_hashes(work.parent) == before)
            work = fresh_copy(scratch, "cap-zero-work", zero)
            if split(report, label + " cap 0", tool, work, SPAN_PART):
                check_spanned(report, "%s %s split of a cap-0 set" % (label, tool.name), work, SPAN_PART)
                read_both(report, "%s %s split of a cap-0 set" % (label, tool.name), work, files, None, clis,
                          scratch, full=False)
            work = fresh_copy(scratch, "cap-zero-work", zero)
            if split(report, label + " cap 0", tool, work, 0):
                report.check("%s: %s split --part-size 0 of a cap-0 set gives one file" % (label, tool.name),
                             parts_table(work.read_bytes()) is None and not sidecars_of(work))
                read_both(report, "%s %s single file from a cap-0 set" % (label, tool.name), work, files, None,
                          clis, scratch, full=False)

        # Largest volume (split and stats agree across the CLIs, and with the files on disk).
        want = largest_file(base)
        for reader in clis:
            rc, doc, err = reader.json("stats", base)
            report.check("%s: %s stats largest_volume_bytes is the largest file (%d)" % (label, reader.name, want),
                         rc == 0 and isinstance(doc, dict) and doc.get("largest_volume_bytes") == want,
                         "exit %d, %s, %s" % (rc, doc, err))
            rc, out, err = reader.run("stats", base)
            report.check("%s: %s stats prints 'largest volume: %d bytes'" % (label, reader.name, want),
                         rc == 0 and ("largest volume: %d bytes" % want) in out, err or out)
        results = {}
        for tool in clis:
            for cap in (SPAN_PART_OTHER, 0):
                work = fresh_copy(scratch, "cap-largest", base)
                rc, doc, err = tool.json("split", work, "--part-size", cap)
                got = doc.get("largest_volume_bytes") if isinstance(doc, dict) else None
                report.check("%s: %s split %d --json largest_volume_bytes is the largest file"
                             % (label, tool.name, cap), rc == 0 and got == largest_file(work),
                             "exit %d, %s vs %s, %s" % (rc, got, largest_file(work), err))
                results[(tool.name, cap)] = got
        for cap in (SPAN_PART_OTHER, 0):
            report.check("%s: split %d --json: both CLIs give the same largest_volume_bytes" % (label, cap),
                         results[(clis[0].name, cap)] == results[(clis[1].name, cap)],
                         "%s vs %s" % (results[(clis[0].name, cap)], results[(clis[1].name, cap)]))

    # Minimum part size (HBA-0062): the same number from both CLIs, and that cap works.
    inputs_files = make_inputs()
    fixtures = [("small", dict(list(rules_files().items())[:2]), False), ("medium", inputs_files, False),
                ("dict", inputs_files, True)]
    for name, fixture_files, trained in fixtures:
        label = "minpart/%s" % name
        base = make_archive(report, label, clis[0], scratch, fixture_files, "minpart-base", trained=trained)
        if base is None:
            continue
        found = {}
        for tool in clis:
            work = fresh_copy(scratch, "minpart-work", base)
            before = file_hashes(work.parent)
            rc, out, err = tool.run("split", work, "--part-size", 16)
            text = err + "\n" + out
            match = re.search(r"too small; the smallest workable cap is (\d+) bytes", text)
            report.check("%s: %s split --part-size 16 reports the smallest workable cap" % (label, tool.name),
                         rc == 1 and match is not None, "exit %d, %s" % (rc, ascii_text(text)))
            found[tool.name] = int(match.group(1)) if match else None
            report.check("%s: %s refusal changed nothing" % (label, tool.name), file_hashes(work.parent) == before)
        report.check("%s: both CLIs report the same minimum (%s)" % (label, found),
                     found[clis[0].name] is not None and found[clis[0].name] == found[clis[1].name])
        minimum = found[clis[0].name]
        if minimum is not None and found[clis[1].name] == minimum:
            for tool in clis:
                work = fresh_copy(scratch, "minpart-work", base)
                rc, out, err = tool.run("split", work, "--part-size", minimum)
                report.check("%s: %s split --part-size %d (the minimum) works" % (label, tool.name, minimum),
                             rc == 0, ascii_text(err or out))


def run_wrongkey(report, clis, scratch, inputs):
    report.begin("wrongkey")
    key_dir = scratch.new_dir("keys")
    later = scratch.unique(scratch.new_dir("inputs"), ".bin")
    later.write_bytes(LATER_DATA)
    for writer in clis:
        for name, trained in (("enc", False), ("enc-dict", True)):
            label = "%s/wrongkey-%s" % (writer.name, name)
            key, wrong = scratch.unique(key_dir, ".key"), scratch.unique(key_dir, ".key")
            if not (writer.run("genkey", key)[0] == 0 and writer.run("genkey", wrong)[0] == 0):
                report.check("%s: genkey" % label, False)
                continue
            archive = scratch.unique(scratch.new_dir("archives"), ".hba")
            if not build(report, label, writer, archive, inputs, True, trained, key):
                continue
            before = file_hashes(archive.parent)
            out_file = scratch.unique(scratch.new_dir("out"), ".bin")
            out_dir = scratch.unique(scratch.new_dir("out"), "")
            commands = [
                ("list", ["list", archive]), ("list --json", ["list", archive, "--json"]), ("tree", ["tree", archive]),
                ("inspect", ["inspect", archive, GOOD_PATH]), ("stats", ["stats", archive]),
                ("verify", ["verify", archive]), ("verify --json", ["verify", archive, "--json"]),
                ("extract", ["extract", archive, GOOD_PATH, out_file]),
                ("extract-all", ["extract-all", archive, out_dir]), ("train-dict", ["train-dict", archive]),
                ("add", ["add", archive, LATER_PATH, later, "--type", "data"]),
                ("remove", ["remove", archive, GOOD_PATH]), ("move", ["move", archive, MOVE_FROM, MOVE_TO]),
                ("compact", ["compact", archive]), ("split", ["split", archive, "--part-size", SPAN_PART]),
            ]
            for reader in clis:
                for what, args in commands:
                    refuse(report, "%s: %s %s with a wrong key says 'wrong key for <archive>'" % (label, reader.name, what),
                           reader, args, key=wrong, must=["wrong key for %s" % archive])
            report.check("%s: no output file written" % label, not out_file.exists())
            report.check("%s: wrong-key commands changed nothing" % label, file_hashes(archive.parent) == before)


def run_cross(report, clis, scratch, span_files, span_inputs):
    report.begin("cross")
    key_dir = scratch.new_dir("keys")
    for tool in clis:
        writer = clis[1] if tool is clis[0] else clis[0]
        for encrypted in (False, True):
            label = "%s-wrote/%s%s" % (writer.name, tool.name, "-enc" if encrypted else "")
            key = None
            if encrypted:
                key = scratch.unique(key_dir, ".key")
                if not report.check("%s: genkey" % label, writer.run("genkey", key)[0] == 0):
                    continue
            archive = scratch.set_dir("cross")
            if not build(report, label, writer, archive, span_inputs, encrypted, False, key):
                continue
            before = blob_map(archive)
            rc, out, err = tool.run("compact", archive, "--recompress", "--level", 3, key=key)
            if report.check("%s: %s compact --recompress --level 3" % (label, tool.name), rc == 0, err or out):
                after = blob_map(archive)
                report.check("%s: compact --recompress re-encoded entries" % label, before != after)
                read_both(report, label + " after compact --recompress --level 3", archive, span_files, key,
                          clis, scratch, full=False)
            if split(report, label, tool, archive, SPAN_PART, key):
                check_spanned(report, label + " after split", archive, SPAN_PART)
                read_both(report, label + " after split", archive, span_files, key, clis, scratch, full=False)


LATE_SMALL_CAP = 1100000  # five 600 KB blobs: one per volume, so primary + 4 sidecars


def run_late(report, clis, scratch):
    """Two cases added late (coordinator, 2026-10-31): a standing .tmp past a gap in the sidecar
    numbering, and device names with spaces before the extension (spec sect. 6, 8)."""
    report.begin("late")
    rnd = random.Random(404)
    files = {"big/raw_%d.bin" % i: rnd.randbytes(600000) for i in range(5)}
    files["small/one.txt"] = b"small neighbour\n" * 20
    later = scratch.unique(scratch.new_dir("inputs"), ".bin")
    later.write_bytes(LATER_DATA)

    # (a) a standing p4.tmp past a gap (set x.hba, p1, p2; no p3), spec sect. 8.
    base = make_archive(report, "late", clis[0], scratch, files, "late-base")
    fixture = None
    if base is not None:
        for cap in (1310720, 1400000, 1250000, 1200000):
            trial = fresh_copy(scratch, "late-trial", base)
            rc, out, err = clis[0].run("split", trial, "--part-size", cap)
            if rc == 0 and len(sidecars_of(trial)) == 2:
                fixture = trial
                break
        if fixture is None:
            report.check("late: found a cap that gives exactly 2 sidecars", False)
    if fixture is not None:
        clean = fresh_copy(scratch, "late-trial", base)
        rc, out, err = clis[0].run("split", clean, "--part-size", LATE_SMALL_CAP)
        report.check("late: the plain split to %d needs >= 4 sidecars (%d)" % (LATE_SMALL_CAP, len(sidecars_of(clean))),
                     rc == 0 and len(sidecars_of(clean)) >= 4)
        victim = None
        for path, offset, stored, flags in parse_index(fixture.read_bytes()):
            victim = (offset, stored)
            if path == "big/raw_4.bin":
                break
        # (a1) On its own source set, a passing full verify makes the stray .tmp stale: the save
        # succeeds, the .tmp is gone and the new set verifies.
        for tool in clis:
            work = fresh_copy(scratch, "late-gap", fixture)
            stray = Path(str(sidecar(work, 4)) + ".tmp")
            stray.write_bytes(b"stray tmp past a gap\n" * 5)
            rc, out, err = tool.run("split", work, "--part-size", LATE_SMALL_CAP)
            report.check("late: %s split over a stray p4.tmp on its own verifying set succeeds" % tool.name,
                         rc == 0, ascii_text(err or out))
            left = [p.name for p in work.parent.iterdir() if p.name.endswith(".tmp")]
            report.check("late: %s left no .tmp after that split" % tool.name, not left, str(left))
            check_spanned(report, "late: %s after that split" % tool.name, work, LATE_SMALL_CAP)
            read_both(report, "late: %s after that split" % tool.name, work, files, None, clis, scratch, full=False)
        # (a2) The current set fails its verify (one corrupt blob), so the stray .tmp may be
        # material of an interrupted save: the save refuses and changes nothing. (The CLIs have no
        # save-as, so a different source set is stood for by a set that does not verify.)
        # (a3) With p2.tmp and p10.tmp: the full message text is compared between the CLIs.
        for what, names in (("p4.tmp", [4]), ("p2.tmp and p10.tmp", [2, 10])):
            texts = {}
            for tool in clis:
                work = fresh_copy(scratch, "late-gap", fixture)
                target, physical = locate(work, victim[0] + victim[1] // 2)
                flip_in_file(target, physical)
                strays = [Path(str(sidecar(work, k)) + ".tmp") for k in names]
                for stray in strays:
                    stray.write_bytes(b"stray tmp\n" * 5)
                before = file_hashes(work.parent)
                rc, out, err = refuse(report, "late: %s split needing >= 4 sidecars over %s (corrupt set) is refused"
                                      % (tool.name, what), tool, ["split", work, "--part-size", LATE_SMALL_CAP],
                                      must=["interrupted save files present"] + [s.name for s in strays])
                report.check("late: %s refusal over %s changed no file" % (tool.name, what),
                             file_hashes(work.parent) == before)
                line = next((ln for ln in (err + "\n" + out).splitlines() if "interrupted save files present" in ln), "")
                line = line[line.index("interrupted save files present"):].replace(str(work.parent), "<dir>")
                texts[tool.name] = line
                if len(names) == 2:
                    report.check("late: %s lists p2.tmp before p10.tmp" % tool.name,
                                 0 <= line.find("hbap2.tmp") < line.find("hbap10.tmp"), line)
            report.check("late: both CLIs print the same interrupted-save text over %s" % what,
                         texts[clis[0].name] == texts[clis[1].name], "%s  VS  %s" % (texts[clis[0].name], texts[clis[1].name]))

    # (b) "CON .txt" and "nul .x": a device name with spaces before the extension is invalid.
    small = make_archive(report, "late", clis[0], scratch, rules_files(), "late-paths")
    if small is not None:
        raw = small.read_bytes()
        for bad in ("CON .txt", "nul .x", "NUL.tar.gz", "a/aux.b.c"):
            for tool in clis:
                work = fresh_copy(scratch, "late-add", small)
                before = file_hashes(work.parent)
                refuse(report, "late: %s add of %s is refused" % (tool.name, ascii(bad)), tool,
                       ["add", work, bad, later, "--type", "data"], must=["invalid entry path"])
                report.check("late: %s refused add of %s changed nothing" % (tool.name, ascii(bad)),
                             file_hashes(work.parent) == before)
            f = forge.Forge(raw)
            f.paths[0] = bad.encode("utf-8")
            target = put_forged(scratch, "late-path", f.to_bytes(relayout=True))
            for reader in clis:
                refuse(report, "late: stored path %s: %s verify refuses" % (ascii(bad), reader.name), reader,
                       ["verify", target], must=["corrupt archive: "])


def whiteout_archive(report, label, writer, scratch, section):
    """a/x.txt and b/y.txt added, then b/y.txt replaced by a whiteout and c/none.txt whited out."""
    archive = scratch.set_dir(section)
    source = scratch.unique(scratch.new_dir("inputs"), ".bin")
    source.write_bytes(b"whiteout section payload\n" * 20)
    steps = [["create", archive], ["add", archive, "a/x.txt", source, "--type", "data"],
             ["add", archive, "b/y.txt", source, "--type", "data"], ["whiteout", archive, "b/y.txt"],
             ["whiteout", archive, "c/none.txt"]]
    for step in steps:
        rc, out, err = writer.run(*step)
        if not report.check("%s: %s %s" % (label, writer.name, step[0]), rc == 0, err or out):
            return None
    return archive


def version_minor(archive):
    return struct.unpack_from("<H", archive.read_bytes()[:8], 4)[0]


def run_whiteout(report, clis, scratch):
    """Whiteouts and the mount stack (spec sect. 5, 10, 13; HBA-0072; contract.md)."""
    report.begin("whiteout")
    made = {}
    for writer in clis:
        label = "whiteout/%s" % writer.name
        archive = whiteout_archive(report, label, writer, scratch, "whiteout-single")
        if archive is None:
            continue
        made[writer.name] = archive
        report.check("%s: version_minor is 1 with a whiteout" % label, version_minor(archive) == 1,
                     "version_minor %d" % version_minor(archive))
        seen = {}
        for reader in clis:
            who = "%s: %s" % (label, reader.name)
            rc, doc, err = reader.json("verify", archive)
            report.check("%s verify" % who, rc == 0 and isinstance(doc, dict) and doc.get("ok") is True, err or doc)
            rc, rows, err = reader.json("list", archive)
            by_path = rows_by_path(rows)
            report.check("%s list shows 3 entries, whiteouts typed whiteout" % who,
                         rc == 0 and by_path is not None and set(by_path) == {"a/x.txt", "b/y.txt", "c/none.txt"}
                         and by_path["b/y.txt"].get("type") == "whiteout" and by_path["c/none.txt"].get("type") == "whiteout"
                         and by_path["a/x.txt"].get("type") == "data", "%s %s" % (err, rows))
            rc, text, err = reader.run("list", archive)
            seen[reader.name] = (rows, text.replace(str(archive), "<a>"))
            target = scratch.unique(scratch.new_dir("out"), ".bin")
            refuse(report, "%s extract of a whiteout fails" % who, reader, ["extract", archive, "b/y.txt", target],
                   must=["'b/y.txt' is a whiteout"])
            out_dir = scratch.unique(scratch.new_dir("out"), "")
            rc, out, err = reader.run("extract-all", archive, out_dir)
            written = sorted(tree_hashes(out_dir)) if out_dir.exists() else None
            report.check("%s extract-all skips whiteouts" % who, rc == 0 and written == ["a/x.txt"],
                         "exit %d, wrote %s, %s" % (rc, written, err or out))
            report.check("%s extract-all counts files written (1)" % who, "extracted 1 entries" in out, out)
        report.check("%s: both CLIs print the same list (json and text)" % label, seen[clis[0].name] == seen[clis[1].name],
                     "%s VS %s" % (seen[clis[0].name], seen[clis[1].name]))
        # Removing every whiteout (with the other CLI) returns the archive to version_minor 0.
        other = clis[1] if writer is clis[0] else clis[0]
        for path in ("b/y.txt", "c/none.txt"):
            rc, out, err = other.run("remove", archive, path)
            report.check("%s: %s remove whiteout %s" % (label, other.name, path), rc == 0, err or out)
        report.check("%s: version_minor is 0 after the whiteouts are removed" % label, version_minor(archive) == 0,
                     "version_minor %d" % version_minor(archive))
    if len(made) == 2:
        rows = [rows_by_path(c.json("list", made[c.name])[1]) for c in clis]
        report.check("whiteout: both writers' archives are removed back to the same list", rows[0] == rows[1])

    # Forged records: type 5, and a whiteout with stored_size set; both refused at open (list and verify).
    for writer in clis:
        label = "whiteout/%s" % writer.name
        archive = whiteout_archive(report, label, writer, scratch, "whiteout-forge")
        if archive is None:
            continue
        raw = archive.read_bytes()
        report.check("%s: forge rebuild is byte-identical" % label, forge.Forge(raw).to_bytes() == raw)
        for what, path, field, value in (("type 5", "a/x.txt", "type", 5), ("stored_size 1", "b/y.txt", "stored_size", 1)):
            f = forge.Forge(raw)
            f.set_rec(f.recs[f.index_of(path)], field, value)
            target = put_forged(scratch, "whiteout-forged", f.to_bytes())
            for reader in clis:
                for command in ("list", "verify"):
                    refuse(report, "%s: forged %s: %s %s refuses" % (label, what, reader.name, command), reader,
                           [command, target], must=["corrupt archive: "])

    # Stack: base (spanned) <- patch (replaced entry, whiteout) <- mod (encrypted).
    rnd = random.Random(77)
    base_files = {"keep/one.txt": b"base one\n" * 30, "shadow/two.txt": b"base two\n" * 30,
                  "gone/three.txt": b"base three\n" * 30, "big/raw_a.bin": rnd.randbytes(600000),
                  "big/raw_b.bin": rnd.randbytes(600000)}
    patch_files = {"shadow/two.txt": b"patch two, replaced\n" * 30, "patch/four.txt": b"patch four\n" * 30}
    mod_files = {"mod/five.txt": b"mod five\n" * 30}
    key = scratch.unique(scratch.new_dir("keys"), ".key")
    if not report.check("whiteout: genkey", clis[0].run("genkey", key)[0] == 0):
        return
    base = make_archive(report, "whiteout/base", clis[0], scratch, base_files, "whiteout-stack")
    patch = make_archive(report, "whiteout/patch", clis[1], scratch, patch_files, "whiteout-stack")
    mod = make_archive(report, "whiteout/mod", clis[1], scratch, mod_files, "whiteout-stack", encrypted=True, key=key)
    if base is None or patch is None or mod is None:
        return
    rc, out, err = clis[0].run("split", base, "--part-size", SPAN_PART)
    report.check("whiteout: base split", rc == 0 and len(sidecars_of(base)) >= 1, err or out)
    rc, out, err = clis[1].run("whiteout", patch, "gone/three.txt")
    report.check("whiteout: patch whiteout", rc == 0, err or out)
    layers = [str(base), str(patch), str(mod)]
    outs = {}
    for reader in clis:
        rc, out, err = reader.run("stack", "list", *layers, key=key)
        rc2, doc, err2 = reader.json("stack", "list", *layers, key=key)
        outs[reader.name] = (rc, out, rc2, doc)
        report.check("whiteout: %s stack list ran" % reader.name, rc == 0 and rc2 == 0 and doc is not None,
                     "%s %s" % (err, err2))
    report.check("whiteout: stack list (text and json) identical", outs[clis[0].name] == outs[clis[1].name],
                 "%s VS %s" % (outs[clis[0].name], outs[clis[1].name]))
    expected = {"big/raw_a.bin": layers[0], "big/raw_b.bin": layers[0], "keep/one.txt": layers[0],
                "mod/five.txt": layers[2], "patch/four.txt": layers[1], "shadow/two.txt": layers[1]}
    doc = outs[clis[0].name][3]
    got = {r.get("path"): r.get("layer") for r in doc.get("paths", [])} if isinstance(doc, dict) else None
    report.check("whiteout: stack list serves the expected paths (gone/three.txt hidden, replaced entry from patch)",
                 got == expected, "got %s" % got)
    text_lines = outs[clis[0].name][1].splitlines()
    report.check("whiteout: stack list text is path<TAB>layer, sorted by path",
                 text_lines == ["%s\t%s" % (p, expected[p]) for p in sorted(expected)], str(text_lines))
    for what, path, want_rc, want_text in (
            ("served", "shadow/two.txt", 0, "served by %s" % layers[1]),
            ("served from the base", "keep/one.txt", 0, "served by %s" % layers[0]),
            ("served from the encrypted top", "mod/five.txt", 0, "served by %s" % layers[2]),
            ("hidden by whiteout", "gone/three.txt", 1, "hidden by whiteout in %s" % layers[1]),
            ("not found", "nope/none.txt", 1, "not found")):
        for reader in clis:
            rc, out, err = reader.run("stack", "find", path, *layers, key=key)
            report.check("whiteout: %s stack find %s" % (reader.name, what),
                         rc == want_rc and out.strip() == want_text, "exit %d, %s, %s" % (rc, out, err))
    refuse(report, "whiteout: stack of an encrypted layer without a key is refused",
           clis[0], ["stack", "list", *layers], must=["key"])
    refuse(report, "whiteout: stack of an encrypted layer without a key is refused (hbacs)",
           clis[1], ["stack", "list", *layers], must=["key"])


def main():
    parser = argparse.ArgumentParser(description="Cross-check hbacli (C++) against hbacs (C#).")
    parser.add_argument("--config", default="Release", choices=["Debug", "Release"])
    parser.add_argument("--real", action="append", default=[], metavar="ARCHIVE",
                        help="a real .hba to cross-read (copied first; sidecars follow it)")
    parser.add_argument("--only", default=",".join(s for s in SECTIONS if s != "real"),
                        help="comma-separated sections (default: all but real; --real adds real)")
    parser.add_argument("--hbacli", help="hbacli.exe to run instead of the build output")
    parser.add_argument("--hbacs", help="hbacs.exe to run instead of the build output")
    parser.add_argument("--scratch", help="scratch folder under working/.claude-working/")
    parser.add_argument("--keep", action="store_true", help="keep the scratch folder")
    parser.add_argument("--verbose", action="store_true", help="print passing checks too")
    parser.add_argument("--mem-limit-mb", type=int, default=8192,
                        help="per-process memory cap for the CLIs it runs (Windows; default 8192)")
    parser.add_argument("--damage-mem-mb", type=int, default=256,
                        help="peak working set a CLI may reach on a damaged input (default 256)")
    parser.add_argument("--regen-golden", action="store_true",
                        help="write the golden archives missing from tools/xcheck/golden/ (deliberate only)")
    parser.add_argument("--regen-all", action="store_true",
                        help="with --regen-golden: rewrite every golden archive, not only the missing ones")
    args = parser.parse_args()

    cli_exe, cs_exe = tool_paths(args.config)
    cli_exe = Path(args.hbacli) if args.hbacli else cli_exe
    cs_exe = Path(args.hbacs) if args.hbacs else cs_exe
    for exe in (cli_exe, cs_exe):
        if not exe.is_file():
            print("xcheck: %s not found; build %s first" % (exe, args.config))
            return 2
    report = Report(args.verbose)
    clis = (Cli("hbacli", cli_exe, report), Cli("hbacs", cs_exe, report))
    sections = [s.strip() for s in args.only.split(",") if s.strip()]
    if args.real and "real" not in sections:
        sections.append("real")
    unknown = [s for s in sections if s not in SECTIONS]
    if unknown:
        print("xcheck: unknown section(s): %s" % ", ".join(unknown))
        return 2

    if not cap_child_memory(args.mem_limit_mb):
        print("xcheck: warning: could not cap child memory; damaged inputs may allocate without bound")
    root = Path(args.scratch) if args.scratch else SCRATCH_PARENT / "pm" / ("xcheck-" + args.config.lower())
    scratch = Scratch(root if root.is_absolute() else REPO / root)
    try:
        if args.regen_golden:
            regen_golden(clis, scratch, args.regen_all)
            return 0
        print("xcheck: %s build, sections %s" % (args.config, ", ".join(sections)))
        files = make_matrix_inputs()
        inputs = write_inputs(scratch, files)
        span_files = dict(files)
        span_files.update(make_span_extra())
        span_inputs = dict(inputs)
        span_inputs.update(write_inputs(scratch, make_span_extra()))
        if "matrix" in sections or "mutate" in sections:
            run_matrix(report, clis, scratch, files, inputs, mutate="mutate" in sections)
        if "damage" in sections:
            run_damage(report, clis, scratch, inputs, span_inputs, args.damage_mem_mb)
        if "keys" in sections:
            run_keys(report, clis, scratch, inputs)
        if "spanned" in sections:
            run_spanned(report, clis, scratch, span_files, span_inputs)
        if "finish" in sections:
            run_finish(report, clis, scratch, span_files, span_inputs)
        if "golden" in sections:
            run_golden(report, clis, scratch)
        if "rules" in sections:
            run_rules(report, clis, scratch)
        if "zstdframe" in sections:
            run_zstdframe(report, clis, scratch)
        if "shared" in sections:
            run_shared(report, clis, scratch)
        if "standing" in sections:
            run_standing(report, clis, scratch)
        if "cap" in sections:
            run_cap(report, clis, scratch)
        if "wrongkey" in sections:
            run_wrongkey(report, clis, scratch, inputs)
        if "cross" in sections:
            run_cross(report, clis, scratch, span_files, span_inputs)
        if "late" in sections:
            run_late(report, clis, scratch)
        if "whiteout" in sections:
            run_whiteout(report, clis, scratch)
        if "selftest" in sections:
            run_selftest(report, clis, args.config)
        if "real" in sections:
            run_real(report, clis, scratch, args.real)
        total = report.passed + len(report.failed)
        print("xcheck: %d checks, %d passed, %d failed; highest CLI peak %.0f MB"
              % (total, report.passed, len(report.failed), report.peak_mb))
        return 1 if report.failed else 0
    finally:
        if args.keep:
            print("xcheck: scratch kept at %s" % scratch.root)
        else:
            scratch.remove()


if __name__ == "__main__":
    sys.exit(main())

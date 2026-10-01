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

Not covered (HBA-0023): entry-level lies under a valid trailer hash (a forged stored_size
or raw_size) need xxh3-128, which Python's standard library lacks; the C++ Debug selftest
covers them for hbacli, and hbacs has no equivalent.

Usage:
  python tools/xcheck/xcheck.py [--config Debug|Release] [--real <a.hba> ...]
                                [--only matrix,mutate,damage,keys,spanned,finish,golden,selftest,real]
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
import shutil
import struct
import subprocess
import sys
from pathlib import Path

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
SECTIONS = ["matrix", "mutate", "damage", "keys", "spanned", "finish", "golden", "selftest", "real"]

# Spanned sets. Both writers reserve 1 MiB of the primary for the parts table, so a cap must
# exceed about 1 MiB plus the directory; the primary's data budget is what is left, and every
# sidecar holds up to the cap. At SPAN_PART the budget is about 250 KB, room for a trained
# dictionary (about 110 KB) in the directory: the spanned sections add three incompressible
# 600 KB entries (make_span_extra) to get two sidecars, and at SPAN_PART_OTHER the same set
# needs one. The golden spanned archives use the plain inputs (about 34 KB of data) at
# GOLDEN_SPAN_PART, whose budget of about 10 KB leaves one small sidecar.
SPAN_PART = 1310720
SPAN_PART_OTHER = 2097152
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
        for folder, dirs, files in os.walk(self.root, topdown=False):
            for name in files:
                os.remove(os.path.join(folder, name))
            for name in dirs:
                os.rmdir(os.path.join(folder, name))
        os.rmdir(self.root)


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

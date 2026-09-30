#!/usr/bin/env python
"""Cross-validation harness for the two .hba implementations (HBA-0004).

Drives the built hbacli (C++, hb::hba) and hbacs (C#, Hba.Core) over a fixed matrix, and
fails on any disagreement between them, or between either one and the expected content:

  matrix   write with each CLI (clear, trained dictionary, encrypted, encrypted +
           dictionary), then read with both: verify, list, stats, inspect, extract (sha256)
  mutate   add / remove with the other CLI, then move / compact (hbacli only), re-read
           with both after every step
  damage   two corrupt entries, a flipped header offset, a truncated copy: both CLIs must
           reject them, and list the same bad entries
  golden   the committed archives in tools/xcheck/golden/, written once by each CLI, must
           still read back exactly (guards the readers against drift)
  real     optional (--real): real archives, copied to scratch first, read by both CLIs

Usage:
  python tools/xcheck/xcheck.py [--config Debug|Release] [--real <a.hba> ...]
                                [--only matrix,mutate,damage,golden,real] [--keep]
                                [--scratch <dir>] [--verbose]
  python tools/xcheck/xcheck.py --regen-golden [--config Release]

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
GOLDEN_VARIANTS = ["clear", "dict", "enc"]
SECTIONS = ["matrix", "mutate", "damage", "golden", "real"]


def ascii_text(value, limit=300):
    text = str(value).encode("ascii", "replace").decode("ascii")
    text = " ".join(text.split())
    return text if len(text) <= limit else text[:limit] + "..."


def sha256(data):
    return hashlib.sha256(data).hexdigest()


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


LATER_PATH = "later/one.txt"
LATER_DATA = b"added by the other implementation\n" * 20
REMOVE_PATH = "data/remove_me.txt"
MOVE_FROM, MOVE_TO = "deep", "moved"
DAMAGE_TARGETS = ["bin/noise.bin", "data/config.json"]


# --- plumbing ----------------------------------------------------------------------------


class Report:
    def __init__(self, verbose):
        self.verbose = verbose
        self.passed = 0
        self.failed = []
        self.section = ""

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


class Cli:
    def __init__(self, name, exe):
        self.name = name
        self.exe = exe

    def run(self, *args, key=None):
        cmd = [str(self.exe)] + [str(a) for a in args]
        if key is not None:
            cmd += ["--keyfile", str(key)]
        try:
            proc = subprocess.run(cmd, capture_output=True, timeout=300)
        except subprocess.TimeoutExpired:
            return 124, "", "timed out after 300 s"
        out = proc.stdout.decode("utf-8", "replace")
        err = proc.stderr.decode("utf-8", "replace")
        return proc.returncode, out, err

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


def parse_index(data):
    """[(path, data_offset, stored_size, flags)] of a single-file archive, per spec sect. 2/4."""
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
        rc, out, err = writer.run("add", archive, path, source, "--type", "data",
                                  key=key if encrypted else None)
        if not report.check("%s: %s add %s" % (label, writer.name, path), rc == 0, err or out):
            return False
    if trained:
        rc, out, err = writer.run("train-dict", archive, key=key if encrypted else None)
        if not report.check("%s: %s train-dict" % (label, writer.name), rc == 0, err or out):
            return False
    return True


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

    for path in sorted(a)[:3]:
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


# --- sections ----------------------------------------------------------------------------


def run_matrix(report, clis, scratch, files, inputs, mutate):
    report.begin("matrix" + (" + mutate" if mutate else ""))
    key_dir = scratch.new_dir("keys")
    built = {}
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
            built[label] = (archive, key)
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
                rc, out, err = tool.run(*args, key=key)
                if not report.check("%s: %s" % (label, step), rc == 0, err or out):
                    break
                if step.endswith("add"):
                    model[LATER_PATH] = LATER_DATA
                elif step.endswith("remove"):
                    model.pop(REMOVE_PATH, None)
                elif step.endswith("move"):
                    model = {(MOVE_TO + p[len(MOVE_FROM):]) if p == MOVE_FROM or p.startswith(MOVE_FROM + "/") else p: d
                             for p, d in model.items()}
                read_both(report, "%s after %s" % (label, step), archive, model, key, clis, scratch,
                          full=index == len(steps) - 1)
    return built


def damaged_copy(scratch, source, change):
    data = bytearray(source.read_bytes())
    change(data)
    target = scratch.unique(scratch.new_dir("damage"), ".hba")
    target.write_bytes(bytes(data))
    return target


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


def run_damage(report, clis, scratch, inputs):
    report.begin("damage")
    for writer in clis:
        label = "%s/damage" % writer.name
        base = scratch.unique(scratch.new_dir("archives"), ".hba")
        if not build(report, label, writer, base, inputs, False, False, None):
            continue
        rows = {path: (offset, stored, flags) for path, offset, stored, flags in parse_index(base.read_bytes())}

        # Two corrupt entries: one stored raw, one zstd-compressed.
        data = bytearray(base.read_bytes())
        for path in DAMAGE_TARGETS:
            offset, stored, _ = rows[path]
            data[offset + stored // 2] ^= 0x5A
        bad = scratch.unique(scratch.new_dir("damage"), ".hba")
        bad.write_bytes(bytes(data))
        lists = {}
        for reader in clis:
            rc, doc, err = reader.json("verify", bad)
            lists[reader.name] = sorted(doc.get("mismatched", [])) if isinstance(doc, dict) else None
            report.check("%s: %s verify rejects 2 corrupt entries" % (label, reader.name),
                         rc == 1 and lists[reader.name] == sorted(DAMAGE_TARGETS),
                         "exit %d, mismatched %s, %s" % (rc, lists[reader.name], err))
            target = scratch.unique(scratch.new_dir("out"), ".bin")
            rc, out, err = reader.run("extract", bad, DAMAGE_TARGETS[0], target)
            report.check("%s: %s extract of a corrupt entry fails, writes nothing" % (label, reader.name),
                         rc != 0 and not target.exists(), "exit %d, file %s" % (rc, target.exists()))
            target = scratch.unique(scratch.new_dir("out"), ".bin")
            rc, out, err = reader.run("extract", bad, "data/one.bin", target)
            report.check("%s: %s extract of a good entry from the damaged file" % (label, reader.name),
                         rc == 0 and target.is_file() and target.read_bytes() == b"\x2a", err or out)
            rc, rows_doc, err = reader.json("list", bad)
            report.check("%s: %s list still works with corrupt entries" % (label, reader.name),
                         rc == 0 and isinstance(rows_doc, list), "exit %d, %s" % (rc, err))

        # Header damage, and a truncated copy: every command must refuse the file.
        cases = [("header: " + what, damaged_copy(scratch, base, change)) for what, change in HEADER_DAMAGE]
        truncated = scratch.unique(scratch.new_dir("damage"), ".hba")
        truncated.write_bytes(base.read_bytes()[:-10])
        cases.append(("file truncated by 10 bytes", truncated))
        for what, damaged in cases:
            for reader in clis:
                for command in ("verify", "list"):
                    rc, out, err = reader.run(command, damaged)
                    report.check("%s: %s %s rejects %s" % (label, reader.name, command, what),
                                 rc == 1, "exit %d, %s" % (rc, err or out))


def run_golden(report, clis, scratch):
    report.begin("golden")
    manifest_path = GOLDEN / "manifest.json"
    if not report.check("golden: manifest present", manifest_path.is_file(), str(manifest_path)):
        return
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    key = GOLDEN / manifest["key"]
    for name, info in sorted(manifest["archives"].items()):
        archive = scratch.unique(scratch.new_dir("golden"), ".hba")
        shutil.copyfile(GOLDEN / name, archive)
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


def run_real(report, clis, scratch, archives):
    report.begin("real")
    for source in archives:
        source = Path(source).resolve()
        folder = scratch.unique(scratch.new_dir("real"), "")
        folder.mkdir()
        copy = folder / source.name
        shutil.copyfile(source, copy)
        part = 1
        while True:  # spanned sidecars name.hbap1, name.hbap2, ...
            sidecar = source.with_name("%s.hbap%d" % (source.stem, part))
            if not sidecar.is_file():
                break
            shutil.copyfile(sidecar, folder / sidecar.name)
            part += 1
        read_both(report, "real %s (%d sidecars)" % (source.name, part - 1), copy, None, None, clis, scratch)


def regen_golden(clis, scratch):
    files = make_inputs()
    inputs = write_inputs(scratch, files)
    GOLDEN.mkdir(parents=True, exist_ok=True)
    key = GOLDEN / "test.key"
    if not key.is_file():
        rc, out, err = clis[0].run("genkey", key)
        if rc != 0:
            raise SystemExit("xcheck: genkey failed: %s" % ascii_text(err or out))
    report = Report(verbose=False)
    manifest = {"note": "Written by tools/xcheck/xcheck.py --regen-golden. test.key is a public test key "
                        "for these fixtures only.",
                "key": key.name, "inputs": {p: sha256(d) for p, d in sorted(files.items())}, "archives": {}}
    for writer in clis:
        for name, encrypted, trained in VARIANTS:
            if name not in GOLDEN_VARIANTS:
                continue
            target = GOLDEN / ("%s-%s.hba" % ("native" if writer is clis[0] else "dotnet", name))
            staging = scratch.unique(scratch.new_dir("regen"), ".hba")
            if not build(report, "regen %s" % target.name, writer, staging, inputs, encrypted, trained, key):
                raise SystemExit("xcheck: could not build %s" % target.name)
            rc, rows, err = writer.json("list", staging, key=key if encrypted else None)
            if rc != 0 or rows is None:
                raise SystemExit("xcheck: list failed on %s: %s" % (target.name, ascii_text(err)))
            shutil.copyfile(staging, target)
            manifest["archives"][target.name] = {"writer": writer.name, "encrypted": encrypted,
                                                 "trained_dictionary": trained, "rows": rows}
            print("wrote %s (%d bytes)" % (target.relative_to(REPO), target.stat().st_size))
    (GOLDEN / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    print("wrote %s" % (GOLDEN / "manifest.json").relative_to(REPO))


def main():
    parser = argparse.ArgumentParser(description="Cross-check hbacli (C++) against hbacs (C#).")
    parser.add_argument("--config", default="Release", choices=["Debug", "Release"])
    parser.add_argument("--real", action="append", default=[], metavar="ARCHIVE",
                        help="a real .hba to cross-read (copied first; sidecars follow it)")
    parser.add_argument("--only", default=",".join(s for s in SECTIONS if s != "real"),
                        help="comma-separated sections (default: all but real; --real adds real)")
    parser.add_argument("--scratch", help="scratch folder under working/.claude-working/")
    parser.add_argument("--keep", action="store_true", help="keep the scratch folder")
    parser.add_argument("--verbose", action="store_true", help="print passing checks too")
    parser.add_argument("--mem-limit-mb", type=int, default=8192,
                        help="per-process memory cap for the CLIs it runs (Windows; default 8192)")
    parser.add_argument("--regen-golden", action="store_true",
                        help="rewrite tools/xcheck/golden/ from the current build (deliberate only)")
    args = parser.parse_args()

    cli_exe, cs_exe = tool_paths(args.config)
    for exe in (cli_exe, cs_exe):
        if not exe.is_file():
            print("xcheck: %s not found; build %s first" % (exe, args.config))
            return 2
    clis = (Cli("hbacli", cli_exe), Cli("hbacs", cs_exe))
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
            regen_golden(clis, scratch)
            return 0
        report = Report(args.verbose)
        print("xcheck: %s build, sections %s" % (args.config, ", ".join(sections)))
        files = make_inputs()
        inputs = write_inputs(scratch, files)
        if "matrix" in sections or "mutate" in sections:
            run_matrix(report, clis, scratch, files, inputs, mutate="mutate" in sections)
        if "damage" in sections:
            run_damage(report, clis, scratch, inputs)
        if "golden" in sections:
            run_golden(report, clis, scratch)
        if "real" in sections:
            run_real(report, clis, scratch, args.real)
        total = report.passed + len(report.failed)
        print("xcheck: %d checks, %d passed, %d failed" % (total, report.passed, len(report.failed)))
        return 1 if report.failed else 0
    finally:
        if args.keep:
            print("xcheck: scratch kept at %s" % scratch.root)
        else:
            scratch.remove()


if __name__ == "__main__":
    sys.exit(main())

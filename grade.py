#!/usr/bin/env python3
"""Autograder for the vsfs PA. Python 3.6+, standard library only.

usage: ./grade.py [OPTIONS] [NAME_SUBSTR...]

  With no NAME_SUBSTR: build every flavour, run every test, print the score.
  With NAME_SUBSTRs: run only the tests whose name contains one of them and print the score of
  those tests.

  --list              print every selected test with its points, repetitions and time limits and
                      the exact command of each repetition, then exit
  --jobs N            run N tests at a time (default: min(4, CPUs this process may use))
  --bin-prefix P      use the binaries already built in P/, P-memcheck/, P-tsan/ instead of
                      build/, build-memcheck/, build-tsan/; neither the rule check nor a build runs
  --keep              save the disk of every flow repetition that fails and got past its run
                      phase, as that phase left it, in a new private directory whose path is
                      printed at the end

A test leaves its output in logs/<test>.log. Every test runs in its own process group and is
killed when its time limit expires. Every test of C and D runs three times: seed 1 plain, seed 2
under TSan and seed 3 under valgrind's memcheck; B_enospc_blocks and B_enospc_inodes run twice,
plain and under memcheck; --list and the test's log show the exact command of each. A
repetition whose checker cannot be built or started on this machine (memcheck needs valgrind, TSan
its runtime) fails its test; the lab machines have both.
"""

import io
import contextlib
import fcntl
import json
import os
import re
import resource
import shlex
import signal
import subprocess
import sys
import tempfile
import threading
import time
from concurrent.futures import ThreadPoolExecutor

timeout_multiplier = 1  # raise on a slow machine: every timeout is multiplied by it

ROOT = os.path.dirname(os.path.realpath(__file__))
LOG_DIR = os.path.join(ROOT, "logs")

# (flavour, build-directory suffix, timeout factor, extra environment).
FLAVOURS = [
    ("plain", "", 1, {}),
    ("memcheck", "-memcheck", 3, {}),
    # io_sync=0: file-descriptor I/O (stdout, pipes) is not a synchronization, so module races
    # between calls that do not overlap in time stay visible.
    ("tsan", "-tsan", 6, {"TSAN_OPTIONS": "halt_on_error=0:io_sync=0"}),
]
FLAVOUR_SUFFIX = dict((f, s) for f, s, _, _ in FLAVOURS)
FLAVOUR_FACTOR = dict((f, k) for f, _, k, _ in FLAVOURS)
FLAVOUR_ENV = dict((f, e) for f, _, _, e in FLAVOURS)

# The command prefix of every flow command, per flavour; valgrind follows the program into every
# phase it forks. valgrind's exit status does not reflect its findings, so each finding is bracketed
# by markers; a definite leak is a finding, memory still reachable at exit is not.
MEMCHECK_MARK = "VSFS-MEMCHECK-BEGIN"
MEMCHECK_END = "VSFS-MEMCHECK-END"
MODULE_WRAPPER = {
    "memcheck": [
        "valgrind",
        "--tool=memcheck",
        "--vgdb=no",
        "--error-markers=%s,%s" % (MEMCHECK_MARK, MEMCHECK_END),
        "--leak-check=full",
        "--show-leak-kinds=definite",
        "--errors-for-leak-kinds=definite",
        "--num-callers=20",
    ],
}
# A phase killed by SIGILL executed a trap; the memcheck build compiles its checks for undefined
# behaviour into traps.
TRAP_REPORT = "killed by SIGILL (a trap, such as a failed undefined-behaviour check)"
# TSan ends a process that reported with this status, also when the report's text was lost (a
# closed stderr).
TSAN_EXITCODE = 66
TSAN_EXIT_REPORT = "exited %d, ThreadSanitizer's status after a report" % TSAN_EXITCODE
SANITIZER_RE = re.compile(
    "|".join(["ThreadSanitizer", re.escape(MEMCHECK_MARK), re.escape(TRAP_REPORT)])
)

UNIT_TIMEOUT = 60

# Settings an option can change.
jobs = min(4, len(os.sched_getaffinity(0)))  # the CPUs this process may run on
bin_prefix = "build"
keep_images = False
image_dir = None  # where --keep saves the disk images of failed repetitions


# -----------------------------------------------------------------------------------------------
# The test table.
#
# A test is a dict: kind, flavour, timeout (seconds, plain flavour), and any kind-specific keys.
# "weights" maps each scored component of a test to its share of the test's points (the shares sum
# to 1); a runner reports which components passed in result["parts"]. Tests with "exclusive" set run
# one at a time, before the parallel ones.
#
# Extension points:
#   add_test(name, **spec)              register a test
#   register_kind(kind, runner, command) runner(name, spec) -> result dict (see make_result);
#                                       command(name, spec) -> argv list shown by --list
#   add_section(title, total, names)    equal shares of total over names
#   add_section_groups(title, [(total, names), ...])
#                                       each group splits its own total equally
# -----------------------------------------------------------------------------------------------
test_cases = {}  # name -> spec
sections = []  # (title, total points, [names])
point_of = {}  # name -> points
kinds = {}  # kind -> (runner, command)

DEFAULT_WEIGHTS = {"run": 1.0}


def register_kind(kind, runner, command):
    kinds[kind] = (runner, command)


def add_test(name, **spec):
    if name in test_cases:
        raise SystemExit("duplicate test name %s" % name)
    spec.setdefault("flavour", "plain")
    spec.setdefault("weights", DEFAULT_WEIGHTS)
    spec["timeout"] = spec.get("timeout", UNIT_TIMEOUT) * FLAVOUR_FACTOR[spec["flavour"]]
    if abs(sum(spec["weights"].values()) - 1.0) > 1e-9:
        raise SystemExit("%s: component weights must sum to 1" % name)
    test_cases[name] = spec
    return name


def add_section_groups(title, groups):
    names = []
    for total, group in groups:
        for n in group:
            point_of[n] = total / float(len(group))
        names += group
    sections.append((title, sum(t for t, _ in groups), names))


def add_section(title, total, names):
    add_section_groups(title, [(total, names)])


def list_unit_functions(binary):
    """The test functions a unit binary advertises with --list. Exits if it cannot run."""
    path = os.path.join(ROOT, bin_prefix, binary)
    try:
        out = subprocess.check_output([path, "--list"], cwd=ROOT)
    except (OSError, subprocess.CalledProcessError):
        return None
    return out.decode(errors="replace").split()


def add_unit(binary, functions):
    names = []
    for f in functions:
        names.append(
            add_test(
                "A_%s_%s" % (binary[len("test_") :], f),
                kind="unit",
                binary=binary,
                function=f,
                timeout=UNIT_TIMEOUT,
            )
        )
    return names


# Section A. The function lists come from the binaries themselves. The points are fixed per binary,
# the 25 split in proportion to the number of tests each binary lists, so that every unit test is
# worth the same; they must be updated with the binaries' test lists. A binary whose listing fails
# is represented by one failing placeholder carrying all of its points, so the total is fixed.
UNIT_POINTS = [("test_inode", 25.0 * 12 / 31), ("test_fs", 25.0 * 19 / 31)]


def run_unlisted(name, c):
    t0 = time.time()
    return make_result(
        name, t0, None, None, b"", b"", ["cannot list the tests of %s" % c["binary"]]
    )


register_kind("unlisted", run_unlisted, lambda name, c: [c["binary"], "--list"])


def register_section_a(list_only):
    """Registers section A; returns the unit binaries whose tests could not be listed."""
    groups, unlisted = [], []
    for binary, points in UNIT_POINTS:
        fns = list_unit_functions(binary)
        if fns:
            groups.append((points, add_unit(binary, fns)))
            continue
        unlisted.append(binary)
        if list_only:
            groups.append((points, []))
        else:
            n = "A_%s_unlisted" % binary[len("test_") :]
            groups.append((points, [add_test(n, kind="unlisted", binary=binary)]))
    groups = [g for g in groups if g[1]]
    add_section_groups("A. Layer units", groups)
    return unlisted


def limits(c):
    """How often a test runs and how long each run may take, as --list shows it."""
    flavours = c.get("flavours")
    if flavours is None:
        return "limit %ds" % (c["timeout"] * timeout_multiplier)
    return ", ".join(
        "seed %d %s %ds" % (k + 1, f, rep_timeout(c, f)) for k, f in enumerate(flavours)
    )


# -----------------------------------------------------------------------------------------------
# Running one test
# -----------------------------------------------------------------------------------------------
live = set()  # processes of running tests, killed on Ctrl-C
live_lock = threading.Lock()
cancelled = threading.Event()


def check_cancelled():
    if cancelled.is_set():
        raise KeyboardInterrupt


def bin_dir(flavour):
    return os.path.join(ROOT, bin_prefix + FLAVOUR_SUFFIX[flavour])


# Every test process carries RUN_MARKER=<pid namespace>:<pid>:<start time> of the grade.py that
# started it, so that a later run can kill what is left of a run that ended without killing its
# tests (see sweep_stale_runs).
RUN_MARKER = "VSFS_GRADE_RUN"
run_id = None  # this run's RUN_MARKER value, or None when the run sets none


def child_env(flavour="plain", extra=None):
    """The environment of a test process. It never inherits ambient valgrind options or an ambient
    grace factor."""
    env = dict(os.environ)
    env.update(FLAVOUR_ENV[flavour])
    env.pop("VALGRIND_OPTS", None)
    env.pop("VSFS_GRACE_FACTOR", None)
    tmp = env.get("TMPDIR")
    if tmp is not None and not os.access(tmp, os.W_OK | os.X_OK):
        env.pop("TMPDIR")  # valgrind and TSan fail to start with an unusable one
    env.pop(RUN_MARKER, None)
    if run_id:
        env[RUN_MARKER] = run_id
    if extra:
        env.update(extra)
    return env


def kill_group(pid):
    try:
        os.killpg(pid, signal.SIGKILL)
    except OSError:
        pass


class Capture:
    """Reads one pipe to EOF on a thread. EOF arrives only when every process holding the pipe has
    exited. Output past HEAD_MAX + TAIL_MAX bytes loses its middle, except the summary lines, the
    failed checks of a unit test and the lines of each checker report, which are always kept; each
    cut leaves a marker."""

    HEAD_MAX = 1 << 18  # bytes of output kept from the start
    TAIL_MAX = 1 << 20  # bytes of the rest kept from the end
    PIECE = 1 << 16  # a longer line is handled in pieces; adjacent lines share items up to this
    CARRY = 256  # bytes of a cut line held back for its next piece; longer than any report marker
    REPORT_RE = re.compile(SANITIZER_RE.pattern.encode())
    REPORT_LINES = 80  # lines kept from the start of a checker report (own_frames reads as many)
    CHECK_FAILED = b": CHECK failed: "  # a unit test's failed check, kept as a summary line is

    def __init__(self, stream):
        self.stream = stream
        self.tag = SUMMARY_TAG.encode()
        self.lock = threading.Lock()  # items, against data() while the thread still reads
        # [kind, bytes] in order: "K" kept line, "H" head, "L" droppable, "G" gap (a byte count).
        self.items = []
        self.loose = 0  # bytes of "L" items
        self.head_left = self.HEAD_MAX
        self.report_left = 0
        self.thread = threading.Thread(target=self._run)
        self.thread.daemon = True
        self.thread.start()

    def _run(self):
        nl_tag = b"\n" + self.tag
        pending = b""
        while True:
            data = self.stream.read1(65536)
            if not data:
                break
            pending += data
            end = pending.rfind(b"\n") + 1
            if end:
                whole, pending = pending[:end], pending[end:]
                if (
                    self.report_left == 0
                    and not whole.startswith(self.tag)
                    and nl_tag not in whole
                    and self.CHECK_FAILED not in whole
                    and not self.REPORT_RE.search(whole)
                ):
                    self._add(whole, False)
                else:
                    for line in whole[:-1].split(b"\n"):
                        self._add(line + b"\n", None)
            if len(pending) > self.PIECE:
                # A marker may span the cut, so the search covers the bytes held back too.
                cut = len(pending) - self.CARRY
                # A failed check is matched within one piece: never cut through one.
                i = pending.find(self.CHECK_FAILED, cut - len(self.CHECK_FAILED) + 1,
                                 cut + len(self.CHECK_FAILED) - 1)
                if 0 <= i < cut:
                    cut = i
                self._add(pending[:cut], self.REPORT_RE.search(pending) is not None)
                pending = pending[cut:]
        if pending:
            self._add(pending, None)

    def _add(self, piece, report):
        """report: whether piece holds the start of a checker report; None: search piece."""
        if report is None:
            report = self.REPORT_RE.search(piece) is not None
        if report:
            self.report_left = self.REPORT_LINES + 1  # the start line, then REPORT_LINES more
        if piece.startswith(self.tag) or self.report_left > 0 or self.CHECK_FAILED in piece:
            kind = "K"
            self.report_left = max(0, self.report_left - 1)
        elif self.head_left > 0:
            kind = "H"
            self.head_left -= len(piece)
        else:
            kind = "L"
        with self.lock:
            last = self.items[-1] if self.items else None
            if kind != "K" and last and last[0] == kind and len(last[1]) < self.PIECE:
                last[1] += piece
            else:
                self.items.append([kind, piece if kind == "K" else bytearray(piece)])
            if kind == "L":
                self.loose += len(piece)
                if self.loose > 2 * self.TAIL_MAX:
                    self._compact()

    def _compact(self):
        """Drops the oldest "L" items down to TAIL_MAX bytes; caller holds lock."""
        out = []
        dropping = True
        for item in self.items:
            if dropping and item[0] == "L" and self.loose - len(item[1]) < self.TAIL_MAX:
                dropping = False  # keep at least TAIL_MAX bytes from the end
            if dropping and item[0] == "L":
                self.loose -= len(item[1])
                if out and out[-1][0] == "G":
                    out[-1][1] += len(item[1])
                else:
                    out.append(["G", len(item[1])])
                continue
            if item[0] == "G" and out and out[-1][0] == "G":
                out[-1][1] += item[1]
                continue
            out.append(item)
        self.items = out

    def data(self, grace):
        self.thread.join(grace)
        with self.lock:
            if self.loose > self.TAIL_MAX:
                self._compact()
            return b"".join(
                b"[... %d bytes of output omitted ...]\n" % item[1] if item[0] == "G" else item[1]
                for item in self.items
            )

    def still_open(self):
        return self.thread.is_alive()


def run_process(cmd, env, timeout_s, cwd=None):
    """Runs cmd in its own session and process group (core dumps are disabled process-wide at startup). Returns
    (returncode, stdout, stderr, note); note is None or why the run was cut short: a timeout, or a
    process that outlived the one started. The whole group is SIGKILLed in either case."""
    proc = None
    try:
        # Cancellation must see every started process, or prevent its launch entirely.
        with live_lock:
            check_cancelled()
            proc = subprocess.Popen(
                cmd,
                cwd=cwd or ROOT,
                env=env,
                stdin=subprocess.DEVNULL,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                start_new_session=True,
            )
            live.add(proc)
        out, err = Capture(proc.stdout), Capture(proc.stderr)
        deadline = time.time() + timeout_s
        note = None
        while proc.poll() is None and time.time() < deadline:
            time.sleep(0.02)
        if proc.poll() is None:
            note = "timeout after %ds" % timeout_s
            kill_group(proc.pid)
        # A process that outlives the one started keeps the pipes open: bound the wait by the same
        # deadline and kill whatever is left.
        for cap in (out, err):
            cap.thread.join(max(0.0, deadline - time.time()))
        if out.still_open() or err.still_open():
            if note is None:
                note = "a process started by the test was still running at the deadline"
            kill_group(proc.pid)
        stdout, stderr = out.data(5.0), err.data(5.0)
        proc.wait()
        kill_group(proc.pid)
        return proc.returncode, stdout, stderr, note
    except BaseException:
        # Unwinding past here would leave the child running with nothing left to kill it.
        if proc is not None:
            kill_group(proc.pid)
            proc.wait()
        raise
    finally:
        with live_lock:
            live.discard(proc)


def write_log(name, stdout, stderr):
    os.makedirs(LOG_DIR, exist_ok=True)
    path = os.path.join(LOG_DIR, name + ".log")
    with open(path, "wb") as f:
        if stdout:
            f.write(b"== stdout ==\n" + stdout)
            if not stdout.endswith(b"\n"):
                f.write(b"\n")
        f.write(b"== stderr ==\n" + stderr)
    return path


# A stack frame in a student file: TSan prints "#0 fn vsfs/fs.c:12 (...)", memcheck
# "at 0x...: fn (fs.c:12)".
OWN_FRAME_RE = re.compile(
    r"#\d+ (\S+) (?:\S*/)?vsfs/((?:inode|fs)\.c:\d+)"
    r"|(?:at|by) 0x[0-9A-Fa-f]+: (\S+) \(((?:inode|fs)\.c:\d+)\)"
)


# The first line of a stack; TSan prints a stack it cannot restore as one line with no frame.
STACK_START_RE = re.compile(r"^\s*#0 |^(==\d+==)?\s+at 0x|^\s*\[failed to restore the stack\]")


def own_frames(lines):
    """For each of the report's first two stacks (a race's two accesses; a bad access and where its
    block was freed), its frames in inode.c or fs.c, innermost first and at most three, as
    `fn file:line < caller file:line`; up to the end of the report."""
    stacks = []
    for line in lines[:80]:
        if SANITIZER_RE.search(line) or MEMCHECK_END in line:
            break
        if STACK_START_RE.match(line):
            if len(stacks) == 2:
                break
            stacks.append([])
        m = OWN_FRAME_RE.search(line)
        if m and stacks and len(stacks[-1]) < 3:
            stacks[-1].append("%s %s" % (m.group(1) or m.group(3), m.group(2) or m.group(4)))
    return [" < ".join(s) for s in stacks if s]


def scan_sanitizer(stderr):
    lines = stderr.decode(errors="replace").splitlines()
    for i, line in enumerate(lines):
        if SANITIZER_RE.search(line):
            # A memcheck marker line carries no detail; the next line names the finding, after a
            # "Thread N:" line when the error is on another thread than the one before it.
            if MEMCHECK_MARK in line:
                rest = "report cut off (see the log)"
                for nxt in lines[i + 1 : i + 3]:
                    nxt = re.sub(r"^==\d+==\s*", "", nxt).strip()
                    if not re.match(r"Thread \d+( .*)?:$", nxt):
                        rest = nxt
                        break
                found = "memcheck: " + rest
            else:
                found = line.strip()
            frames = own_frames(lines[i + 1 :])
            return found + (" [in your code: %s]" % "; ".join(frames) if frames else "")
    return None


def last_line(data):
    """The last nonblank line of a process's output, stripped, or ""."""
    lines = data.decode(errors="replace").strip().splitlines()
    return lines[-1].strip() if lines else ""


def make_result(name, t0, rc, note, stdout, stderr, problems, parts=None, sanitizer=None):
    """One record. Verdict priority: TIMEOUT, SANITIZER, CRASH, WRONG, PASS. `sanitizer` is None in
    the plain flavour, else the output in which a sanitizer report fails the test. `parts` maps each
    scored component to whether it passed; without it the single component "run" passes exactly
    when the verdict is PASS. On a non-PASS verdict, components absent from `parts` fail and those
    present stand, except that a sanitizer report fails every component."""
    r = dict(
        name=name,
        elapsed_s=round(time.time() - t0, 3),
        log_path=write_log(name, stdout, stderr),
        passed=False,
    )
    san = scan_sanitizer(sanitizer) if sanitizer is not None else None
    if note and note.startswith("timeout"):
        r.update(verdict="TIMEOUT", detail=note)
    elif san:
        r.update(verdict="SANITIZER", detail=san[:300])
    elif rc is not None and rc < 0:
        detail = "killed by signal %d (%s)" % (-rc, signal_name(-rc))
        last = last_line(stderr)
        r.update(verdict="CRASH", detail=detail + (": " + last[-200:] if last else ""))
    elif note:
        r.update(verdict="WRONG", detail=note)
    elif problems:
        r.update(verdict="WRONG", detail="; ".join(problems)[:600])
    else:
        r.update(verdict="PASS", detail="", passed=True)
    if parts is None:
        parts = {"run": r["passed"]}
    parts = dict(parts)
    weights = test_cases[name]["weights"] if name in test_cases else DEFAULT_WEIGHTS
    if r["verdict"] == "SANITIZER":
        parts = dict((k, False) for k in weights)
    elif r["verdict"] != "PASS":
        # Components the caller decided stand (a finished run phase keeps its share when a later
        # phase times out); every component it did not decide fails.
        for k in weights:
            parts.setdefault(k, False)
    r["parts"] = parts
    r["passed"] = r["passed"] and all(parts.values())
    return r


def harness_error(name, e):
    return dict(
        name=name,
        passed=False,
        parts={},
        verdict="WRONG",
        elapsed_s=0.0,
        log_path=None,
        detail="harness error: %s: %s" % (type(e).__name__, e),
    )


def unit_command(name, c):
    return [os.path.join(bin_dir(c["flavour"]), c["binary"]), "--run", c["function"]]


UNIT_CHECK_RE = re.compile(r"^(harness/tests/[A-Za-z0-9_]+\.c):(\d+): CHECK failed")


def check_comment(check_line):
    """The comment just above a failed CHECK of a unit test, which states the rule the check holds
    the code to, or None. It ends within four code lines above the CHECK, with no blank line and
    inside the same function (a function's own header comment describes the helper, not the
    rule)."""
    m = UNIT_CHECK_RE.match(check_line)
    if not m:
        return None
    try:
        with open(os.path.join(ROOT, m.group(1)), encoding="utf-8", errors="replace") as f:
            src = f.read().splitlines()
    except OSError:
        return None
    i, code = int(m.group(2)) - 2, 0
    while 0 <= i < len(src) and code <= 4:
        if not src[i].strip():
            return None
        if not src[i][:1].isspace() and not src[i].lstrip().startswith(("/*", "*")):
            return None
        if src[i].strip().endswith("*/"):
            end = i
            while i >= 0 and "/*" not in src[i]:
                i -= 1
            if i < 0:
                return None
            words = []
            for l in src[i : end + 1]:
                l = re.sub(r"^\*\s?", "", re.sub(r"\*/$", "", re.sub(r"^/\*+\s?", "", l.strip())))
                words.append(l)
            return " ".join(" ".join(words).split()) or None
        code += 1
        i -= 1
    return None


def run_unit(name, c):
    t0 = time.time()
    rc, out, err, note = run_process(
        unit_command(name, c), child_env(c["flavour"]), c["timeout"] * timeout_multiplier
    )
    problems = []
    if rc is not None and rc > 0:
        lines = err.decode(errors="replace").strip().splitlines() or [""]
        first = next((l for l in lines if "CHECK failed" in l), lines[0])
        msg = first[:300] + ("; " + lines[-1][:100] if lines[-1] != first else "")
        why = check_comment(first)
        if why:
            msg += " [the test's comment above it: %s]" % why[:300]
        problems.append("exit %d: %s" % (rc, msg))
    elif rc == 0 and not out.decode(errors="replace").endswith(
        "%s: %s passed\n" % (c["binary"], c["function"])
    ):
        # The harness reports success as the last output of the process, so a process that
        # ended before the test function returned never printed it.
        problems.append("exit 0 before the test function finished (no success report)")
    return make_result(
        name, t0, rc, note, out, err, problems, sanitizer=err if c["flavour"] != "plain" else None
    )


register_kind("unit", run_unit, unit_command)


def hang_command(name, c):
    return ["sleep", "1000"]


def run_hang(name, c):
    t0 = time.time()
    rc, out, err, note = run_process(
        hang_command(name, c), child_env(), c["timeout"] * timeout_multiplier
    )
    return make_result(name, t0, rc, note, out, err, [])


register_kind("hang", run_hang, hang_command)


# -----------------------------------------------------------------------------------------------
# Flow tests: one full test of a program
#
#   add_flow(section, name, prog, threads, scale=1, variant="", latency_us=0, timeout=60,
#            flavours=("plain",), contract=False, unmount=False)
#
# registers the test "<section>_<name>". `prog` is a program of the build directory; the words after
# the first are its CASE (`seqtest open_create`). Repetition k is one command with seed k, run from
# the build directory of the k-th of `flavours` and under that flavour's wrapper:
#
#   prog [CASE] --threads T --scale N --seed S [--variant V] [--latency-us L]
#
# Every program formats the one disk of vsfs/inode.h (64 blocks, 80 inodes), and every
# test's data fits it with room to spare, except where a test fills it on purpose. The program runs
# every phase of the test itself (see harness/apps/app.h): format, setup when it
# has one, run, fsck, verify (or mount), fsck. It prints one summary line per phase and per fsck,
# and the test is judged from those lines alone. The run component holds when format exited 0 (in a
# checker repetition with any status: its report is judged on its own) with result ok, and setup
# (when present) and run each have result ok and a drained line, the statistics line a phase prints
# once every descriptor is closed and before it unmounts; with contract, the run's drained line must
# also count no disk-contract violation. The post component
# holds when the fsck after run is clean, verify (or mount) has result ok and a drained line, and
# the fsck after verify is clean. What happens after a phase has drained (the unmount and the exit)
# counts only with unmount, which requires every mount phase to exit 0 with status ok; the program
# kills a phase that has drained and has not exited UNMOUNT_GRACE seconds later (end "hung").
# Section C scores the components 60/40; every other section needs both for any points. `timeout`
# is a hang guard per plain repetition, times the flavour's factor for the others: a repetition
# still running when it expires is killed with its whole process group, and the test ends there.
# In a checker flavour a report anywhere in the command's stderr fails the test, and so does a phase
# ending by SIGILL or, under TSan, exiting 66; a checker this machine cannot run fails the
# repetition.
# -----------------------------------------------------------------------------------------------
FLOW_WEIGHTS = {"C": {"run": 0.6, "post": 0.4}}
SUMMARY_TAG = '{"phase":'
FLOW_PHASES = ("format", "setup", "run", "verify", "mount")  # in the order a program runs them
# Seconds in the plain flavour; the program multiplies them by $VSFS_GRACE_FACTOR.
UNMOUNT_GRACE = 5


def flow_args(c, seed, flavour):
    words = c["prog"].split()
    cmd = [os.path.join(bin_dir(flavour), words[0])] + words[1:]
    cmd += ["--threads", str(c["threads"]), "--scale", str(c["scale"]), "--seed", str(seed)]
    if c["variant"]:
        cmd += ["--variant", c["variant"]]
    if c["latency_us"]:
        cmd += ["--latency-us", str(c["latency_us"])]
    return cmd


def grace_factor(flavour):
    """The program's unmount-grace factor: the flavour's timeout factor times timeout_multiplier."""
    return FLAVOUR_FACTOR[flavour] * timeout_multiplier


def flow_env(flavour):
    """The variables a flow command of the flavour sets on top of child_env's environment."""
    env = dict(FLAVOUR_ENV[flavour])
    env["VSFS_GRACE_FACTOR"] = "%g" % grace_factor(flavour)
    return env


def flow_env_words(flavour):
    """`env NAME=VALUE ...` for the variables of flow_env whose value differs from what the program
    assumes when they are unset, or nothing: the prefix that makes a shown command run as the
    grader runs it."""
    words = [
        "%s=%s" % kv
        for kv in sorted(flow_env(flavour).items())
        if kv != ("VSFS_GRACE_FACTOR", "1")
    ]
    return ["env"] + words if words else []


def rep_timeout(c, flavour):
    """The hang guard of a repetition in the flavour, in seconds."""
    return c["timeout"] * FLAVOUR_FACTOR[flavour] * timeout_multiplier


def flow_cmd(c, rep):
    """The argv of repetition rep (from 0), under its flavour's wrapper."""
    flavour = c["flavours"][rep]
    return MODULE_WRAPPER.get(flavour, []) + flow_args(c, rep + 1, flavour)


def flow_command(name, c):
    return flow_env_words(c["flavours"][0]) + flow_cmd(c, 0)


def summaries(stdout, twice=None):
    """The program's summary lines by key: the phase, or "fsck:run" and "fsck:verify" for the
    checks. The last line of a key wins; a key seen again is appended to `twice`, since the
    program prints each summary once and a second line came from elsewhere. The program relays
    what a phase prints a line at a time, each line ended by a newline, with the phase's name in
    front, so no relayed line starts with SUMMARY_TAG; any other character that ends a line
    elsewhere is part of the line here."""
    found = {}
    for line in stdout.decode(errors="replace").split("\n"):
        if not line.startswith(SUMMARY_TAG):
            continue
        try:
            s = json.loads(line)
        except ValueError:
            continue
        key = s.get("phase") if isinstance(s, dict) else None
        if key == "fsck":
            key = "fsck:%s" % s.get("after")
        if isinstance(key, str):
            if key in found and twice is not None:
                twice.append(key)
            found[key] = s
    return found


def member(s, key):
    """The object member key of the summary s, or None."""
    v = s.get(key)
    return v if isinstance(v, dict) else None


def signal_name(signum):
    try:
        return signal.Signals(signum).name
    except (TypeError, ValueError):
        return "signal %s" % signum


def describe_end(s, grace):
    """How a phase ended, from its summary: its exit status or signal, and the status and err of
    its status line."""
    end, code = s.get("end"), s.get("code")
    if end == "exit":
        how = "exit %s" % code
    elif end == "signal":
        how = "killed by signal %s (%s)" % (code, signal_name(code))
    elif end == "hung":
        how = "killed: it had not exited %gs after it had drained" % grace
    else:
        how = "it could not be started, or its exit status is unknown"
    st = member(s, "status")
    if st:
        how += ", status %s" % json.dumps(st.get("status"))
        err = st.get("err")
        if isinstance(err, int) and err > 0:
            how += ", err %d (%s)" % (err, os.strerror(err))
    return how


def program_end(rc, note, stderr):
    """How the command ended, for a summary it did not print."""
    if note:
        return note
    if rc < 0:
        return "the program was killed by signal %d (%s)" % (-rc, signal_name(-rc))
    last = last_line(stderr)
    return "the program exited %d%s" % (rc, (": " + last[-200:]) if last else "")


def shown(cmd):
    """cmd as a shell command, with paths in this checkout relative to it."""
    return " ".join(
        shlex.quote(os.path.relpath(w, ROOT) if w.startswith(ROOT) else w) for w in cmd
    )


def flow_repetition(name, c, rep, result, log_out, log_err, checked):
    """Runs repetition rep and judges it from its summaries: records its components in
    result["run"][rep] and result["post"][rep] and its failures in result["problems"], and appends
    its output to the logs and, in a checker flavour, to checked. Returns the note of a repetition
    cut off by its time limit, else None."""
    flavour = c["flavours"][rep]
    reps = len(c["flavours"])
    checker = flavour != "plain"
    grace = UNMOUNT_GRACE * grace_factor(flavour)
    prefix = ""
    if reps > 1:
        prefix = "rep %d%s: " % (rep + 1, " (%s)" % flavour if checker else "")
    if not runnable.get(flavour, False):
        result["problems"].append(
            prefix + "cannot run here: this machine lacks %s (the lab machines have it)"
            % CHECKER_NEEDS[flavour]
        )
        return None
    cmd = flow_cmd(c, rep)
    image = None
    if image_dir:
        image = os.path.join(image_dir, name + (".rep%d" % (rep + 1) if reps > 1 else "") + ".img")
        cmd += ["--save-image", image]
    env = child_env(flavour, flow_env(flavour))
    rc, out, err, note = run_process(cmd, env, rep_timeout(c, flavour))
    twice = []
    s = summaries(out, twice)
    ended = program_end(rc, note, err)
    problems = result["problems"]
    notes = []

    def fail(msg):
        problems.append(prefix + msg)

    def mount_phase(key, when):
        """Whether the mount phase key returned with result ok and drained."""
        ph = s.get(key)
        if ph is None:
            fail("%s: no summary (%s)" % (key, ended))
            return False
        end, r, st = ph.get("end"), member(ph, "result"), member(ph, "status")
        if end is None:
            fail("%s: %s" % (key, describe_end(ph, grace)))
            return False
        if st and st.get("status") == "mount_failed":
            e = st.get("err")
            why = os.strerror(e) if isinstance(e, int) and e > 0 else "?"
            fail(
                '%s: vsfs_mount failed at the %s: status "mount_failed", err %s (%s)'
                % (key, when, e, why)
            )
            return False
        if r and r.get("ok") is not True:
            fail("%s: %s" % (key, r.get("fail") or describe_end(ph, grace)))
            return False
        if not r or member(ph, "drained") is None:
            fail("%s: ended before it had drained: %s" % (key, describe_end(ph, grace)))
            return False
        if end == "hung" and not c["unmount"]:
            notes.append("%s had not exited %gs after it had drained; killed" % (key, grace))
        return True

    def unmounted(key):
        """Whether the mount phase key exited 0 with status ok."""
        ph = s[key]
        st = member(ph, "status")
        if ph.get("end") == "exit" and ph.get("code") == 0 and st and st.get("status") == "ok":
            return True
        if ph.get("end") == "hung":
            fail("%s: had not exited %gs after it had drained" % (key, grace))
        else:
            fail("%s: unmount: %s" % (key, describe_end(ph, grace)))
        return False

    def contract(key):
        d = member(s[key], "drained")
        v = d.get("violations") if d else None
        if v == 0:
            return True
        if v is None:
            fail("disk contract: the %s phase printed no violations count" % key)
        else:
            fail(
                "disk contract: %s times two requests to one block were in flight together, one "
                "of them a write (first: %s)" % (v, d.get("first_violation"))
            )
        return False

    def fsck(after, label):
        f = s.get("fsck:" + after)
        if f is None:
            fail("%s: no summary (%s)" % (label, ended))
            return False
        if f.get("clean") is True:
            return True
        errs = f.get("errors")
        errs = errs[:3] if isinstance(errs, list) and errs else ["not clean"]
        fail("%s: %s" % (label, "; ".join(str(e) for e in errs)))
        return False

    def judge():
        fmt = s.get("format")
        if fmt is None:
            fail("format: no summary (%s)" % ended)
            return
        r = member(fmt, "result")
        exited = fmt.get("end") == "exit" and (fmt.get("code") == 0 or checker)
        if not (exited and r and r.get("ok") is True):
            # Every later phase ran on a disk that was not formatted.
            fail("format: %s" % ((r and r.get("fail")) or describe_end(fmt, grace)))
            return
        run_good = True
        for key in ("setup", "run"):
            if key == "setup" and key not in s:
                continue
            good = mount_phase(key, "start")
            if good and c["unmount"]:
                good = unmounted(key)
            if good and key == "run" and c["contract"]:
                good = contract(key)
            run_good = run_good and good
        result["run"][rep] = run_good
        post_good = fsck("run", "fsck")
        key = "mount" if "mount" in s else "verify" if "verify" in s else None
        if key is None:
            fail("verify (or mount): no summary (%s)" % ended)
            good = False
        else:
            good = mount_phase(key, "restart")
        if good and c["unmount"]:
            good = unmounted(key)
        post_good = fsck("verify", "fsck after verify") and good and post_good
        result["post"][rep] = post_good

    judge()
    for key in twice:
        fail("%s: its summary line was printed more than once" % key)
        result["run"][rep] = result["post"][rep] = False
    if note and not note.startswith("timeout"):
        fail(note)
        result["run"][rep] = result["post"][rep] = False
        note = None
    reports = []
    if checker:
        reports.append(err)
        for key in FLOW_PHASES:
            if key in s and s[key].get("end") == "signal" and s[key].get("code") == signal.SIGILL:
                reports.append(b"\n%s: %s\n" % (key.encode(), TRAP_REPORT.encode()))
            if (flavour == "tsan" and key in s and s[key].get("end") == "exit"
                    and s[key].get("code") == TSAN_EXITCODE):
                reports.append(b"\n%s: %s\n" % (key.encode(), TSAN_EXIT_REPORT.encode()))
        if rc == -signal.SIGILL:
            reports.append(b"\nthe program: %s\n" % TRAP_REPORT.encode())
        if flavour == "tsan" and rc == TSAN_EXITCODE:
            reports.append(b"\nthe program: %s\n" % TSAN_EXIT_REPORT.encode())
        checked += reports
    passed = result["run"][rep] and result["post"][rep] and not note
    if image and passed and not scan_sanitizer(b"".join(reports)):
        try:
            os.unlink(image)
        except OSError:
            pass
    if out and not out.endswith(b"\n"):
        out += b"\n"
    shown_cmd = shown(flow_env_words(flavour) + cmd)
    log_out.append(b"== rep %d: %s ==\n" % (rep + 1, shown_cmd.encode()) + out)
    if notes:
        log_out.append(b"== grade.py ==\n" + "".join(n + "\n" for n in notes).encode())
    log_err.append(b"== rep %d ==\n" % (rep + 1) + err)
    return note


def run_flow(name, c):
    t0 = time.time()
    reps = len(c["flavours"])
    result = dict(run=[False] * reps, post=[False] * reps, problems=[])
    log_out, log_err, checked = [], [], []
    note = None
    for rep in range(reps):
        note = flow_repetition(name, c, rep, result, log_out, log_err, checked)
        if note:
            if reps > 1:
                note += " in repetition %d" % (rep + 1)
            break
    run_ok, post_ok = all(result["run"]), all(result["post"])
    if c["weights"].keys() == {"run"}:
        parts = {"run": run_ok and post_ok}
    else:
        parts = {"run": run_ok, "post": post_ok}
    return make_result(
        name,
        t0,
        None,
        note,
        b"".join(log_out),
        b"".join(log_err),
        result["problems"],
        parts=parts,
        sanitizer=b"".join(checked) if set(c["flavours"]) != set(["plain"]) else None,
    )


register_kind("flow", run_flow, flow_command)


def add_flow(
    section,
    name,
    prog,
    threads,
    scale=1,
    variant="",
    latency_us=0,
    timeout=60,
    flavours=("plain",),
    contract=False,
    unmount=False,
):
    return add_test(
        "%s_%s" % (section, name),
        kind="flow",
        flavours=list(flavours),
        prog=prog,
        threads=threads,
        scale=scale,
        variant=variant,
        latency_us=latency_us,
        reps=len(flavours),
        contract=contract,
        unmount=unmount,
        timeout=timeout,
        weights=FLOW_WEIGHTS.get(section, DEFAULT_WEIGHTS),
    )


def run_test(name, c):
    """One test, and never an exception: whatever the tested program does, it loses that test
    instead of ending the run. KeyboardInterrupt is not an Exception, so Ctrl-C still propagates."""
    check_cancelled()
    if not runnable.get(c["flavour"], False):
        return dict(
            name=name,
            passed=False,
            parts={},
            verdict="SKIPPED",
            elapsed_s=0.0,
            log_path=None,
            detail="no runtime",
        )
    try:
        return kinds[c["kind"]][0](name, c)
    except Exception as e:
        return harness_error(name, e)


TIMEOUT_HINT = (
    "hint: a test that hangs runs until its time limit (--list shows it), and its TSan and memcheck "
    "repetitions have 6 and 3 times that limit; while a test hangs, run only it: ./grade.py NAME. "
    "A hang is usually a deadlock (a thread locking a lock it holds, or two locks taken in both "
    "orders): run the command of --list NAME under gdb and get every thread's stack (the guide's "
    "Reference)"
)
CRASH_HINT = (
    "hint: to see where a crash happened, run the command of --list NAME under gdb and type bt at "
    "the signal (the guide's Reference shows how for a program with phases); an abort inside "
    "malloc or free usually means a block was written past its end or freed twice: run the "
    "command under valgrind"
)
hinted = set()  # the hints this run has printed


def report(r):
    if r["passed"]:
        print("****SUCCESS: %s****" % r["name"])
    elif r["verdict"] == "SKIPPED":
        print("****SKIPPED (%s): %s****" % (r["detail"], r["name"]))
    else:
        print("****FAILED: %s****" % r["name"])
        print("%s: %s" % (r["verdict"], r["detail"]))
        if r.get("log_path"):
            print("See %s for error details" % os.path.relpath(r["log_path"], ROOT))
        if r["verdict"] == "TIMEOUT":
            hint = TIMEOUT_HINT
        elif "killed by signal" in r["detail"]:
            hint = CRASH_HINT
        else:
            hint = None
        if hint and hint not in hinted:
            hinted.add(hint)
            print(hint)
    sys.stdout.flush()


# -----------------------------------------------------------------------------------------------
# Tests left running. A grade.py that is killed with SIGKILL cannot kill its tests, and a program
# whose phase is stuck inside a call waits for it without limit. The next run kills them: every test
# process carries RUN_MARKER, which names the grade.py that started it.
# -----------------------------------------------------------------------------------------------
def process_start(pid):
    """The start time of process pid in clock ticks since boot, or None when there is none."""
    try:
        with open("/proc/%d/stat" % pid, "rb") as f:
            st = f.read()
    except OSError:
        return None
    # The second field, the command name, is in parentheses and may contain anything.
    fields = st[st.rfind(b")") + 2 :].split()
    try:
        return int(fields[19])
    except (IndexError, ValueError):
        return None


def pid_namespace():
    """The identity of this process's pid namespace, or None when /proc does not show this process
    under its own pid (no /proc, or the /proc of another pid namespace)."""
    try:
        if os.readlink("/proc/self") != str(os.getpid()):
            return None
        st = os.stat("/proc/self/ns/pid")
    except OSError:
        return None
    return "%d-%d" % (st.st_dev, st.st_ino)


def new_run_id():
    """This run's RUN_MARKER value, or None when its namespace or start time is unknown."""
    ns, start = pid_namespace(), process_start(os.getpid())
    if ns is None or start is None:
        return None
    return "%s:%d:%d" % (ns, os.getpid(), start)


def sweep_stale_runs():
    """Kills the process group of every process that carries the RUN_MARKER of a grade.py of this
    pid namespace that is gone; the pid and start time tell a gone run from one whose pid was
    reused. A marker of another namespace names a pid that means nothing here, and the environment
    of another user's process cannot be read: neither is ever touched."""
    if not run_id:
        return
    ns = run_id.split(":")[0]
    tag = (RUN_MARKER + "=").encode()
    try:
        pids = [int(e) for e in os.listdir("/proc") if e.isdigit()]
    except OSError:
        return
    for pid in pids:
        if pid == os.getpid():
            continue
        try:
            with open("/proc/%d/environ" % pid, "rb") as f:
                env = f.read().split(b"\0")
            rid = next((v[len(tag) :] for v in env if v.startswith(tag)), None)
            if rid is None:
                continue
            owner = rid.decode(errors="replace").split(":")
            if len(owner) != 3 or owner[0] != ns:
                continue
            if process_start(int(owner[1])) == int(owner[2]):
                continue
            pgid = os.getpgid(pid)
        except (OSError, ValueError):
            continue
        if pgid != os.getpgrp():
            kill_group(pgid)


# -----------------------------------------------------------------------------------------------
# Build, run, score
# -----------------------------------------------------------------------------------------------
def make_env():
    """The environment of make: the variables the Makefile takes from the environment to choose
    where it builds and what it compiles must not come from the user's shell, nor from an outer
    make (`make test BUILD=x` passes BUILD=x down in MAKEFLAGS)."""
    env = dict(os.environ)
    for k in ("BUILD", "SRC_DIR", "PMOD_DIR", "MAKEFILES", "MAKEFLAGS", "MFLAGS", "MAKELEVEL"):
        env.pop(k, None)
    return env


@contextlib.contextmanager
def build_lock():
    """Two graders in one tree would run two makes over the same objects; the second waits."""
    try:
        fd = os.open(os.path.join(ROOT, ".grade.lock"), os.O_RDWR | os.O_CREAT, 0o644)
    except OSError:
        yield
        return
    try:
        try:
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError:
                if "build_lock" not in hinted:
                    hinted.add("build_lock")
                    sys.stderr.write(
                        "grade.py: waiting for another grade.py building in this directory\n"
                    )
                    sys.stderr.flush()
                fcntl.flock(fd, fcntl.LOCK_EX)
        except OSError:
            pass
        yield
    finally:
        os.close(fd)


def build(targets):
    """Runs `make <target>` for each target in turn; returns (ok, output of the first failure)."""
    for target in targets:
        cmd = ["make", "-j%d" % jobs] + ([target] if target else [])
        try:
            with build_lock():
                r = subprocess.run(
                    cmd,
                    cwd=ROOT,
                    env=make_env(),
                    stdout=subprocess.PIPE,
                    stderr=subprocess.STDOUT,
                    timeout=900 * timeout_multiplier,
                )
        except subprocess.TimeoutExpired:
            return False, "%s did not finish" % " ".join(cmd)
        if r.returncode != 0:
            return False, "%s failed:\n%s" % (
                " ".join(cmd),
                r.stdout.decode(errors="replace")[-3000:],
            )
    return True, ""


def check_symbols():
    """Runs the rule gate (`make check-symbols`); returns (ok, lines naming the violations, other
    output of a failed run)."""
    try:
        with build_lock():
            r = subprocess.run(
                ["make", "-s", "check-symbols"],
                cwd=ROOT,
                env=make_env(),
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                timeout=900 * timeout_multiplier,
            )
    except subprocess.TimeoutExpired:
        return False, [], "make check-symbols did not finish"
    if r.returncode == 0:
        return True, [], ""
    lines = r.stdout.decode(errors="replace").splitlines()
    found = [l for l in lines if l.startswith(("banned", "layer violation", "redefinition"))]
    return False, found, "" if found else "\n".join(lines)[-3000:]


runnable = {"plain": True}  # flavour -> whether its programs can run here
CHECKER_NEEDS = {"memcheck": "valgrind", "tsan": "the TSan runtime (libtsan)"}


def flavours_of(name):
    """The flavours a test runs in: one per repetition of a flow, else its own."""
    c = test_cases[name]
    return c.get("flavours") or [c["flavour"]]


def flavour_runs(flavour, programs):
    """Whether every program a flavour's tests start exists in its build directory, and the first
    starts under the flavour's wrapper and rejects a bad flag as a usage error. A sanitizer runtime
    the machine lacks shows up as a failed build (no programs) or as programs the loader cannot
    start, a missing valgrind as a wrapper that cannot start."""
    d = bin_dir(flavour)
    if not all(os.access(os.path.join(d, p), os.X_OK) for p in programs):
        return False
    if not programs:
        return True
    try:
        rc, _, _, note = run_process(
            MODULE_WRAPPER.get(flavour, []) + [os.path.join(d, programs[0]), "--bad-flag"],
            child_env(flavour),
            60,
        )
    except OSError:
        return False
    return note is None and rc == 2  # its usage error


def flow_programs(names):
    return sorted(
        set(test_cases[n]["prog"].split()[0] for n in names if test_cases[n]["kind"] == "flow")
    )


def earned(name, result):
    """Points a test earned: its points times the weights of its passed components."""
    if result is None:
        return 0.0
    parts = result.get("parts", {})
    w = test_cases[name]["weights"]
    return point_of[name] * sum(w[k] for k in w if parts.get(k))


def score(selected, results, everything, interrupted=False):
    sel = set(selected)
    total = [0.0, 0.0]
    print()
    print("%-42s %s" % ("Section", "Points"))
    for title, _, names in sections:
        names = [n for n in names if n in sel]
        if not names:
            continue
        got = sum(earned(n, results.get(n)) for n in names)
        mx = sum(point_of[n] for n in names)
        print("%-42s %6.2f / %6.2f" % (title, got, mx))
        total[0] += got
        total[1] += mx
    print(
        "%s: %.2f / %.2f"
        % (
            "Score (interrupted; tests not finished count 0)"
            if interrupted
            else "Score" if everything else "Score (selected tests only)",
            total[0],
            total[1],
        )
    )


def usage(msg=None):
    if msg:
        sys.stderr.write("grade.py: %s\n" % msg)
    sys.stderr.write(__doc__)
    return 2


def on_terminate(signum, frame):
    raise KeyboardInterrupt


def main(argv):
    resource.setrlimit(resource.RLIMIT_CORE, (0, resource.getrlimit(resource.RLIMIT_CORE)[1]))
    # Details quote what the tests printed; in a non-UTF-8 locale escape what it cannot encode.
    if sys.stdout.encoding.replace("-", "").lower() != "utf8":
        enc = sys.stdout.encoding
        sys.stdout = io.TextIOWrapper(sys.stdout.detach(), encoding=enc, errors="backslashreplace")
    global jobs, bin_prefix, keep_images, image_dir, run_id
    cancelled.clear()
    names, list_only = [], False
    i = 0
    while i < len(argv):
        a = argv[i]
        if a in ("--jobs", "--bin-prefix"):
            if i + 1 >= len(argv):
                return usage("%s needs a value" % a)
            v = argv[i + 1]
            i += 2
            if a == "--jobs":
                try:
                    jobs = max(1, int(v))
                except ValueError:
                    return usage("--jobs needs an integer, not %s" % v)
            else:
                bin_prefix = v.rstrip("/")
            continue
        if a == "--list":
            list_only = True
        elif a == "--keep":
            keep_images = True
        elif a in ("-h", "--help"):
            return usage()
        elif a.startswith("-"):
            return usage("unknown option %s" % a)
        else:
            names.append(a)
        i += 1

    prebuilt = bin_prefix != "build"
    if not prebuilt and not list_only:
        ok, found, detail = check_symbols()
        if not ok:
            if found:
                print("****FAILED: rules****")
                print("The submission uses what the assignment forbids, so no test was run:")
                for l in found:
                    print("  " + l)
                if any(l.startswith(("banned construct", "banned instruction")) for l in found):
                    print(
                        "A banned atomic, assembly, CPU pause, inlined block copy or sanitizer "
                        "opt-out construct anywhere in vsfs/inode.c or vsfs/fs.c counts, comments "
                        "included, however it is spelled."
                    )
                if any(l.startswith(("banned definition", "banned section")) for l in found):
                    print(
                        "No code of yours may run when the program starts or ends (constructors, "
                        "destructors), and no global name of yours may start with an underscore or "
                        "be one the C library defines: make helpers static."
                    )
                if any(l.startswith("banned symbol: __pthread_") for l in found):
                    print(
                        "A __pthread_ name comes from a pthread macro, such as "
                        "pthread_cleanup_push/pop (thread cancellation, which is not allowed)."
                    )
                if any(l.startswith("redefinition") for l in found):
                    print(
                        "Define only the functions of your own two files; a function the provided "
                        "code defines (the allocator's included) may not be defined again."
                    )
                if any(l.startswith("layer violation") for l in found):
                    print(
                        "fs.c may call only the functions of fs.h and the inode_* functions of "
                        "inode.h, never the disk, and inode.c only those of inode.h and vdisk.h: "
                        "a helper fs.c needs belongs in fs.c, and every helper is static."
                    )
            else:
                # No rule was named: the rule gate could not preprocess or compile the module.
                print("****FAILED: make****")
                print("BUILD: %s" % detail)
                print("The build failed, so no test was run.")
            print("\nScore: 0.00 / 100.00")
            return 1
    if not prebuilt:
        # The binaries must exist before the unit tests can be listed.
        ok, detail = build([""])
        if not ok and not list_only:
            print("****FAILED: make****")
            print("BUILD: %s" % detail)
            print("The build failed, so no test was run.")
            print("\nScore: 0.00 / 100.00")
            return 1

    unlisted = register_section_a(list_only)
    for hook in extension_hooks:
        hook()
    selftest = os.environ.get("VSFS_GRADE_SELFTEST")
    if selftest == "hang":
        add_section(
            "Selftest", 1, [add_test("selftest_hang", kind="hang", timeout=2)]
        )

    if selftest in ("flow", "unmount"):
        prog = os.environ.get("VSFS_GRADE_SELFTEST_PROG", "seqtest open_create")
        # Scored as section C is, so that the two components show in the score.
        FLOW_WEIGHTS["S"] = FLOW_WEIGHTS["C"]
        flow = add_flow("S", "flow", prog, 1, timeout=3, unmount=selftest == "unmount")
        add_section("Selftest", 1, [flow])

    selected = [
        n
        for n in test_cases
        if not names or any(s in n for s in names)
    ]
    if names and not selected:
        sys.stderr.write("grade.py: no test name contains %s\n" % " or ".join(names))
        return 2
    if list_only:
        try:
            for n in selected:
                c = test_cases[n]
                cmd = kinds[c["kind"]][1](n, c)
                print("%-40s %6.2f  %-36s %s" % (n, point_of[n], limits(c), shown(cmd)))
                for rep in range(1, len(c.get("flavours", []))):
                    f = c["flavours"][rep]
                    print("%-40s %6s  %-36s %s" % ("", "", "seed %d %s:" % (rep + 1, f),
                                                   shown(flow_env_words(f) + flow_cmd(c, rep))))
            sys.stdout.flush()
        except BrokenPipeError:
            # The reader (for example `head`) went away: leave quietly, and keep the interpreter's
            # flush at exit from failing on the closed pipe.
            os.dup2(os.open(os.devnull, os.O_WRONLY), sys.stdout.fileno())
        if unlisted:
            sys.stderr.write(
                "note: section A lists no test of %s, which cannot run (run make to see why)\n"
                % ", ".join(os.path.join(bin_prefix, b) for b in unlisted)
            )
        return 0

    sanitized = sorted(set(f for n in selected for f in flavours_of(n)) - set(["plain"]))
    built = {}
    if not prebuilt:
        for flavour in sanitized:
            built[flavour], detail = build([flavour])
            if not built[flavour]:
                print("note: the %s build failed, so its tests fail and score 0." % flavour)
                print(detail)
    everything = not names

    signal.signal(signal.SIGTERM, on_terminate)
    signal.signal(signal.SIGHUP, on_terminate)
    results = {}
    status = 0
    pool = ThreadPoolExecutor(max_workers=jobs)
    futures = []
    saved_sigint = None
    try:
        run_id = new_run_id()
        sweep_stale_runs()
        if keep_images:
            image_dir = tempfile.mkdtemp(prefix="vsfs-images-")
        try:
            os.makedirs(LOG_DIR, exist_ok=True)
        except OSError as e:
            sys.stderr.write(
                "grade.py: cannot use %s for the test logs: %s\n" % (LOG_DIR, e.strerror)
            )
            return 2
        for flavour in sanitized:
            if not built.get(flavour, True):
                runnable[flavour] = False
                continue
            runnable[flavour] = flavour_runs(
                flavour, flow_programs(n for n in selected if flavour in flavours_of(n))
            )
            if not runnable[flavour]:
                print(
                    "note: the %s programs cannot run here, so its tests fail and score 0." % flavour
                )
        try:
            exclusive = [n for n in selected if test_cases[n].get("exclusive")]
            parallel = [n for n in selected if not test_cases[n].get("exclusive")]
            for n in exclusive:
                results[n] = run_test(n, test_cases[n])
                report(results[n])
            for n in parallel:
                futures.append((n, pool.submit(run_test, n, test_cases[n])))
            for n, f in futures:
                results[n] = f.result()
                report(results[n])
        except (KeyboardInterrupt, BrokenPipeError) as e:
            # With no reader left for the output, the remaining tests are not worth running.
            saved_sigint = signal.signal(signal.SIGINT, signal.SIG_IGN)
            with live_lock:
                cancelled.set()
                procs = list(live)
            for p in procs:
                kill_group(p.pid)
            for _, f in futures:
                f.cancel()
            if isinstance(e, BrokenPipeError):
                raise
            print("\nInterrupted: killing the running tests")
            status = 130
        finally:
            try:
                pool.shutdown(wait=True)
            finally:
                if saved_sigint is not None:
                    signal.signal(signal.SIGINT, saved_sigint)
    finally:
        if image_dir:
            try:
                kept = os.listdir(image_dir)
                if not kept:
                    os.rmdir(image_dir)
            except OSError:
                kept = True
            if kept:
                print("disk images of the failed repetitions kept in %s" % image_dir)
            else:
                print("no repetition failed, so no disk image was kept")
    score(selected, results, everything, status == 130)
    return status


extension_hooks = []  # called by later sections to register their tests after section A


# -----------------------------------------------------------------------------------------------
# Section B: sequential full stack
# -----------------------------------------------------------------------------------------------
B_CASES = [
    "open_create",
    "open_noent",
    "names",
    "unlink_basic",
    "unlink_while_open",
    "rw_offsets",
    "rw_edge",
    "holes",
    "max_file",
    "enospc_blocks",
    "enospc_inodes",
    "readdir_basic",
    "stat_basic",
    "errors_badf",
    "persist_remount",
    "seek",
]


# The cases that fill the disk or the inode table also run under memcheck: no other test reaches the
# -ENOSPC paths of the full stack, so a leak or a bad access there would otherwise go unseen.
B_MEMCHECK = ("enospc_blocks", "enospc_inodes")


def register_section_b():
    names = []
    for case in B_CASES:
        flavours = ("plain", "memcheck") if case in B_MEMCHECK else ("plain",)
        names.append(add_flow("B", case, "seqtest " + case, 1, flavours=flavours))
    add_section("B. Sequential full stack", 25, names)


extension_hooks.append(register_section_b)


# (name, prog, threads, scale). A correct module never needs more than about 75% of the 56 data
# blocks and the 77 file inodes for a test, under any interleaving.
C_CASES = [
    ("pagedb_t4", "pagedb", 4, 7),
    ("pagedb_t8", "pagedb", 8, 7),
    ("fsx_t4", "fsx", 4, 8),
    ("fsx_t8", "fsx", 8, 4),
    ("createrace_t8", "createrace", 8, 8),
    ("createrace_t16", "createrace", 16, 8),
]


# Every test of C and D runs its three repetitions plain, under TSan and under memcheck.
CHECKED_REPS = ("plain", "tsan", "memcheck")


def register_section_c():
    names = []
    for name, prog, threads, scale in C_CASES:
        names.append(
            add_flow(
                "C",
                name,
                prog,
                threads=threads,
                scale=scale,
                latency_us=20,
                flavours=CHECKED_REPS,
                timeout=60,
            )
        )
    add_section("C. Concurrent applications", 40, names)


extension_hooks.append(register_section_c)


# Section D. The gate cases stall a call inside the disk on file block 5 of X (in diff_file_grow, on
# the zero fill of the block it takes) and require another operation to finish meanwhile; the
# contract cases count the run phase's disk-contract violations.
# (case, threads, scale, latency_us, contract)
D_CASES = [
    ("diff_file_read", 2, 1, 20, False),
    ("diff_file_write", 2, 1, 20, False),
    ("diff_file_grow", 2, 1, 20, False),
    ("diff_file_create", 2, 1, 20, False),
    ("same_file_read", 2, 1, 20, False),
    ("contract_inode_block", 8, 100, 50, True),
    ("contract_create", 8, 6, 50, True),
]


def register_section_d():
    names = []
    for case, threads, scale, latency_us, contract in D_CASES:
        names.append(
            add_flow(
                "D",
                case,
                "progress " + case,
                threads=threads,
                scale=scale,
                latency_us=latency_us,
                flavours=CHECKED_REPS,
                contract=contract,
                timeout=60,
            )
        )
    add_section("D. Progress and disk contract", 10, names)


extension_hooks.append(register_section_d)


if __name__ == "__main__":
    try:
        rc = main(sys.argv[1:])
        sys.stdout.flush()
    except KeyboardInterrupt:
        sys.stderr.write("\ngrade.py: interrupted\n")
        rc = 130
    except BrokenPipeError:
        # The reader of the output went away: leave quietly.
        os.dup2(os.open(os.devnull, os.O_WRONLY), sys.stdout.fileno())
        rc = 141
    sys.exit(rc)

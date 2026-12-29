"""Types the same keys into vi and into vim, and compares the files that come of it.

    python3 tests/tools/vi_and_vim.py VI [-n CASES] [-s SEED] [-k KIND] [--least PERCENT]

The keys are commands put together at random, and a # is typed at the end where the cursor is,
so that its place is compared too. Where vi is meant to differ from vim, no such keys are made.
"""

import argparse
import concurrent.futures
import fcntl
import os
import pty
import random
import select
import shutil
import struct
import sys
import tempfile
import termios
import time

ROWS, COLS = 24, 80
VIM = ["vim", "-N", "-u", "NONE", "-i", "NONE", "-n", "--not-a-term", "--cmd",
       "set nocp bs=2 nojs shm=atTIsW nomore sw=8 ts=8 noai cpo-=c enc=utf-8 fencs=utf-8 noro nf= scroll=11 nosol sol"]
ESC = "\x1b"


def run(argv, keys, path, wait, dumb):
    pid, fd = pty.fork()
    if pid == 0:
        fcntl.ioctl(0, termios.TIOCSWINSZ, struct.pack("HHHH", ROWS, COLS, 0, 0))
        env = dict(os.environ, TERM="dumb" if dumb else "xterm", EXINIT="", HOME="/nowhere", LC_ALL="C.UTF-8",
                   UBSAN_OPTIONS="halt_on_error=1")
        os.execvpe(argv[0], argv + [path], env)
    out, end, left = b"", time.time() + wait, keys
    status = None
    while time.time() < end:
        ready, writable, _ = select.select([fd], [fd] if left and out else [], [], 0.05)
        if writable:
            left = left[os.write(fd, left[:200]):]
        if ready:
            try:
                data = os.read(fd, 65536)
            except OSError:
                data = b""
            if not data:
                break
            out += data
    got, status = os.waitpid(pid, 0 if time.time() < end else os.WNOHANG)
    if not got:
        os.kill(pid, 9)
        os.waitpid(pid, 0)
        status = "did not end"
    os.close(fd)
    return status, out


def compare(vi, text, keys, settings=""):
    work = tempfile.mkdtemp(prefix="vi-")
    try:
        keys = (f":set {settings}\r" if settings else "") + keys + ESC + "i#" + ESC + ":wq!\r"
        results = []
        for name in "vi", "vim":
            path = os.path.join(work, name)
            with open(path, "w") as f:
                f.write(text)
            argv = [vi] if name == "vi" else VIM
            status, out = run(argv, keys.encode(), path, 6, name == "vim")
            with open(path, errors="replace") as f:
                results.append(f.read())
            if status:
                results[-1] = f"status {status}: {out[-1500:].decode(errors='replace')}"
        return results
    finally:
        shutil.rmtree(work)


WORDS = ["the", "quick", "fox-trot", "a", "foo", "foo_bar", "x1", "(one", "two)", "{", "}", "end.", "Yes!", "it's", "[3]", "+=", "é", "naïve",
         "foo", "bar", "b.a", "\t", "if", "ab"]


def a_text(r):
    lines = []
    for _ in range(r.randint(1, 14)):
        kind = r.random()
        if kind < 0.15:
            lines.append("")
        else:
            lines.append(r.choice(["", "", "  ", "\t", "    "]) + r.choice([" ", " ", "  "]).join(r.choice(WORDS) for _ in range(r.randint(1, 8))))
    return "\n".join(lines) + "\n"


def count(r):
    return str(r.randint(2, 5)) if r.random() < 0.3 else ""


def motion(r, op=False):
    simple = list("hjklwbeWBE0^$G") + ["gg", "fo", "Fo", "t ", "T ", ";", ",", "+", "-", "_", "%", "}", "{", " ", "\x7f", "3|", "n", "N",
                                       "/fo\r", "?a\r", "/b.\r", "'a", "`a", "\r", "/o*x\r", "/e$\r", "*"]
    m = r.choice(simple)
    return m if m in ("0", "^") else count(r) + m


def typed(r):
    return "".join(r.choice(["a", "b ", "foo", " ", ".", "é", "X y"]) for _ in range(r.randint(0, 3)))


def edit(r, kind):
    reg = '"' + r.choice("abAB") if r.random() < 0.12 else ""
    choices = [
        lambda: reg + count(r) + r.choice("dcy") + motion(r, True),
        lambda: reg + count(r) + r.choice(["dd", "yy", "cc", "Y", "D", "C", "S"]),
        lambda: reg + count(r) + r.choice(["x", "X", "s"]),
        lambda: reg + count(r) + r.choice("pP"),
        lambda: count(r) + r.choice(["J", "~", "r" + r.choice("zé\r"), "rq"]),
        lambda: r.choice("<>") + motion(r, True),
        lambda: count(r) + r.choice([">>", "<<"]),
        lambda: count(r) + r.choice("iaIAoO") + typed(r) + r.choice(["", "", "\r" + typed(r), "\x7f", "\x7f\x7f\x7f", "\x17"]) + ESC,
        lambda: count(r) + "R" + typed(r) + r.choice(["", "\x7f"]) + ESC,
        lambda: count(r) + ".",
        lambda: "ma",
    ]
    if kind == "undo":
        choices += [lambda: count(r) + "u", lambda: "\x12", lambda: "u"] * 3
    if kind == "ex":
        choices = [lambda: (":" + ex(r) + "\r").replace(":yy:", "yy:")] * 3 + choices[:3]
    s = r.choice(choices)()
    if s.lstrip('"abAB0123456789')[:1] in tuple("cCsS") and s[-1] != ESC and not s.startswith(":"):
        s += typed(r) + ESC
    return s


def pattern(r):
    return r.choice(["foo", "o", "a*", "^", "$", "o*", "[a-f]", r"\(fo\)*", r"\<", r"\>", r"\<foo\>", "^  *", r"o\{2\}", r"\(.\)\1", "x*$", ".", "é",
                     r"[^ ]", r"[^ ]*", r"\(foo\|bar\)", r"fo\+", r"b\?a", "[[:space:]]", r"\(o\|fo\)*x", "^.*o", r"\(a*\)*b", r"\w\+", r"\s*$",
                     r"\(\w\+\) \(\w\+\)"])


def ex(r):
    line = lambda: r.choice(["1", ".", "$", "2", "3", ".+1", "$-1", "/foo/", "?a?", "'a"])
    where = r.choice(["", "%", "%", line(), "2,3", ".,.+1", "1,.", ".,$", "1,/o/"])
    with_ = r.choice(["X", "", "&&", r"<\1>", r"\u&", r"\U&\E.", r"a\rb", "é", r"\&", r"[\0]"])
    return r.choice([
        lambda: f"{where}s/{pattern(r)}/{with_}/" + r.choice(["", "g", "g", "gi"]),
        lambda: f"{where}s/{pattern(r)}/{with_}/" + r.choice(["", "g", "g"]),
        lambda: where + r.choice(["d", "y", "j", ">", "<", "d a", "y b", "j!"]),
        lambda: "yy:" + r.choice(["", ".", "1", "$", "0"]) + "pu",
        lambda: where + r.choice(["m", "t", "co"]) + r.choice(["0", "$", ".", "1", "'a"]),
        lambda: r.choice(["g", "v"]) + f"/{pattern(r)}/" + r.choice(["d", "s/o/0/g", "j", ">", "m0", "t.", "s//Q/"]),
        lambda: line(),
        lambda: where + "ka",
    ])()


def a_case(kind, seed):
    r = random.Random(f"{kind} {seed}")
    text = a_text(r)
    keys = "".join(edit(r, kind) if r.random() < 0.6 else motion(r) for _ in range(r.randint(1, 3 if kind != "undo" else 7)))
    # O and what follows it could be taken for an arrow's, coming after Esc
    return text, keys.replace(ESC + "O", ESC + "mzO")


def main():
    p = argparse.ArgumentParser()
    p.add_argument("vi")
    p.add_argument("-n", type=int, default=300)
    p.add_argument("-s", type=int, default=0)
    p.add_argument("-k", default="plain,undo,ex")
    p.add_argument("-c", type=int, default=6, help="how many of those that differ to show")
    p.add_argument("--least", type=float, default=100, help="how many in a hundred have to be the same")
    a = p.parse_args()
    vi, bad, total = os.path.abspath(a.vi), [], 0

    def one(job):
        kind, seed = job
        text, keys = a_case(kind, seed)
        return kind, seed, text, keys, compare(vi, text, keys)

    jobs = [(kind, seed) for kind in a.k.split(",") for seed in range(a.s, a.s + a.n)]
    with concurrent.futures.ThreadPoolExecutor(12) as pool:
        for kind, seed, text, keys, (ours, theirs) in pool.map(one, jobs):
            total += 1
            if ours != theirs:
                bad.append((len(keys) + len(text) / 4, kind, seed, text, keys, ours, theirs))
    for _, kind, seed, text, keys, ours, theirs in sorted(bad)[:a.c]:
        print(f"--- {kind} {seed}: keys {keys!r}\n text {text!r}\n   vi {ours!r}\n  vim {theirs!r}")
    print(f"{total - len(bad)} of {total} the same")
    return 1 if (total - len(bad)) * 100 < a.least * total else 0


if __name__ == "__main__":
    sys.exit(main())

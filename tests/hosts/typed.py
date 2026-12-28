"""Inputs of several lines typed at a terminal, one line at a time, in funk's
REPL and in funk-live (projects/funk/cli/input.h).
   typed.py FUNK FUNK_LIVE"""
import os, pty, select, sys, time

out = b""


def session(cmd, steps):
    """Each step is typed, then its answer awaited."""
    global out
    pid, fd = pty.fork()
    if pid == 0:
        os.execv(cmd[0], cmd)
    out = b""

    def wait(text, since):
        end = time.time() + 30
        while text.encode() not in out[since:].replace(b"\r", b""):
            if time.time() > end:
                sys.exit(f"FAIL: {cmd}: no {text!r} in {out[since:]!r}")
            if select.select([fd], [], [], 0.1)[0]:
                read(fd)

    def read(fd):
        global out
        try:
            out += os.read(fd, 65536)
        except OSError:
            sys.exit(f"FAIL: {cmd} ended: {out!r}")

    wait("> ", 0)
    for text, answer in steps:
        since = len(out)
        os.write(fd, text.encode())
        wait(answer, since)
    os.write(fd, b":q\n")
    os.waitpid(pid, 0)
    os.close(fd)


P, M = "funk> ", "  | "
session([sys.argv[1]], [
    ("1 + 2\n", "\n3\n" + P),
    ("  * 3\n", "\n7\n" + P),  # an operator line continues the last input
    ("sum [1,\n", "\n" + M), ("2,\n", "\n" + M), ("3]\n", "\n6\n" + P),
    ("f x = case x of\n", "\n" + M), ("  1 -> 2\n", "\n" + M), ("  n -> n\n", "\n" + M), ("\n", "\n" + P),
    ("f 5\n", "\n5\n" + P),
    ("k :: Int -> Int\n", "not in scope: `k`\n" + P), ("k x = x + 1\n", P), ("k 3\n", "\n4\n" + P),
    ("a = 1\nb = a\n  + 5\nb\n", "6\n" + P),  # a paste
    ("sum [1,\n", "\n" + M), ("\n", "found end of input\n" + P), ("5\n", "\n5\n" + P),
])
session([sys.argv[2], "--print", "--dirt", "57120", "--cycle", "300"], [
    ('d1 $ s "bd"\n', "s=s:bd"),
    ("  # gain 0.5\n", "gain=f:3f000000"),
    ('d1 $ stack [\n', M), ('s "sn",\n', M), ('s "cp"]\n', "s=s:cp"),
])
print("PASS")

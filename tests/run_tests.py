#!/usr/bin/env python3
"""Run CollabWrite's tests: the C unit tests, then the integration tests.

    python3 tests/run_tests.py            # everything
    python3 tests/run_tests.py editor ot  # only tests whose name contains a word

Build first with `make test-build` (or just run `make test`). Each integration
test gets a fresh temporary folder and a time limit; a test that runs over is
stopped along with any server it started. Exits non-zero if anything failed.
"""
import os, signal, socket, subprocess, sys, tempfile, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HELPERS = os.path.join("build", "tests")
UNIT = ["test_diff", "test_password", "test_ot", "test_doc_sync"]
INTEGRATION = ["test_documents", "test_users", "test_passwords", "test_access", "test_versions", "test_revisions",
               "test_slow_client", "test_sync_bots", "test_reconnect", "test_editor", "test_tls", "test_undo", "test_manage"]
TIME_LIMIT = int(os.environ.get("TEST_TIME_LIMIT", "600"))
PORT = 12345


def port_in_use(wait=0):
    """Whether something listens on PORT, after waiting up to `wait` seconds for
    it to go (a server just killed with its test can take a moment to exit)."""
    end = time.time() + wait
    while True:
        try:
            socket.create_connection(("127.0.0.1", PORT), timeout=0.5).close()
        except OSError:
            return False
        if time.time() >= end:
            return True
        time.sleep(0.2)


def run(cmd, env):
    """Run cmd in its own process group; returns (passed, output, seconds)."""
    start = time.time()
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                         text=True, env=env, start_new_session=True)
    try:
        out, _ = p.communicate(timeout=TIME_LIMIT)
        timed_out = False
    except subprocess.TimeoutExpired:
        os.killpg(p.pid, signal.SIGKILL)
        out, _ = p.communicate()
        out += f"\n(stopped after {TIME_LIMIT} s)"
        timed_out = True
    # Anything the test left behind (a server, the editor) goes too.
    try:
        os.killpg(p.pid, signal.SIGKILL)
    except (ProcessLookupError, PermissionError):
        pass
    return p.returncode == 0 and not timed_out, out, time.time() - start


def annotate(name, out):
    """On GitHub Actions, attach a failure summary to the run as an annotation,
    so it shows on the run and pull request pages."""
    if not os.environ.get("GITHUB_ACTIONS"):
        return
    lines = out.rstrip().splitlines()
    fails = [l for l in lines if l.startswith("FAIL")][:15]
    tail = lines[-40:]
    text = "\n".join(fails + ["--- end of output ---"] + tail)[-8000:]
    text = text.replace("%", "%25").replace("\r", "").replace("\n", "%0A")
    print(f"::error title={name} failed::{text}", flush=True)


def main():
    os.chdir(ROOT)
    words = [w.lower() for w in sys.argv[1:]]
    wanted = lambda name: not words or any(w in name for w in words)

    missing = [p for p in ["server", "editor"] + [os.path.join(HELPERS, n) for n in UNIT + ["sync_bot"]]
               if not os.path.exists(p)]
    if missing:
        print("Missing binaries:", ", ".join(missing), "- run `make test-build` first.")
        return 2

    env = dict(os.environ)
    env.setdefault("HELPERS", HELPERS)
    env["PYTHONUNBUFFERED"] = "1"
    env["LSAN_OPTIONS"] = f"suppressions={os.path.join(ROOT, 'tests', 'lsan.supp')}:print_suppressions=0"

    results = []
    for name in UNIT:
        if wanted(name):
            results.append((name,) + run([os.path.join(HELPERS, name)], env))
            print(f"{'PASS' if results[-1][1] else 'FAIL'}  {name:18} {results[-1][3]:6.1f} s", flush=True)

    if any(wanted(n) for n in INTEGRATION) and port_in_use():
        print(f"Port {PORT} is in use (a server left running?). Stop it and try again.")
        return 2

    for name in INTEGRATION:
        if not wanted(name):
            continue
        if port_in_use(wait=15):
            # Left behind by the previous test: report what ran so far rather
            # than hide its failure.
            out = f"Port {PORT} was still in use after the previous test; stopped here."
            print(out, flush=True)
            results.append((name, False, out, 0.0))
            break
        with tempfile.TemporaryDirectory(prefix=f"collabwrite-{name}-") as tmp:
            results.append((name,) + run([sys.executable, f"tests/integration/{name}.py", tmp], env))
        print(f"{'PASS' if results[-1][1] else 'FAIL'}  {name:18} {results[-1][3]:6.1f} s", flush=True)

    failed = [r for r in results if not r[1]]
    for name, _, out, _ in failed:
        print(f"\n===== {name} output =====\n{out.rstrip()}")
        annotate(name, out)
    print(f"\n{len(results) - len(failed)} of {len(results)} test programs passed.")
    return 1 if failed or not results else 0


if __name__ == "__main__":
    sys.exit(main())

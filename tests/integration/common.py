"""Shared setup for the integration tests.

Each test is a plain script: `python3 tests/integration/test_x.py [workdir]`.
It runs from the repository root (so ./server, ./editor and
SourceCode/words.txt are found), keeps its databases in `workdir` (a fresh
temporary folder if none is given), prints PASS/FAIL lines and exits with
status 0 only if every check passed. tests/run_tests.py runs them all.

Environment:
  SERVER   server binary to test (default ./server)
  HELPERS  folder with helper binaries such as sync_bot (default build/tests)
"""
import os, socket, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
os.chdir(ROOT)

PORT = 12345
SERVER = os.environ.get("SERVER", "./server")
HELPERS = os.environ.get("HELPERS", "build/tests")
SP = sys.argv[1] if len(sys.argv) > 1 else tempfile.mkdtemp(prefix="collabwrite-test-")
os.makedirs(SP, exist_ok=True)


def require_free_port():
    """The tests start their own server on PORT; refuse to run against another one."""
    try:
        socket.create_connection(("127.0.0.1", PORT), timeout=0.5).close()
    except OSError:
        return
    print(f"ERROR: something is already listening on port {PORT} (a server left running?). "
          "Stop it and run the tests again.")
    sys.stdout.flush()
    os._exit(2)


require_free_port()

_ok = True


def check(name, cond, detail=""):
    global _ok
    print(("PASS " if cond else "FAIL ") + name, "" if cond else repr(detail)[:1500])
    sys.stdout.flush()
    _ok &= bool(cond)


def finish():
    """Print the summary and exit; os._exit so reader threads can't keep us alive."""
    print("ALL OK" if _ok else "SOME FAILED")
    sys.stdout.flush()
    os._exit(0 if _ok else 1)

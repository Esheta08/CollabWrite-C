"""A client that stops reading must not freeze the server; it is disconnected after 4 MB of backlog."""
from common import *
import socket, subprocess, time, sys, signal, os, threading, shutil
BIN=SERVER; DB=SP+"/s.db"
for f in (DB, DB+"-wal", DB+"-shm"):
    if os.path.exists(f): os.remove(f)
shutil.copy("SourceCode/words.txt", SP+"/dict.txt")
srv=subprocess.Popen([BIN,"-P","-d",DB,"-w",SP+"/dict.txt"],stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True)
for _ in range(100):
    try: socket.create_connection(("127.0.0.1",12345)).close(); time.sleep(.2); break
    except OSError: time.sleep(.1)

class Reader:
    """A well-behaved client: always reading."""
    def __init__(self, name):
        self.s=socket.create_connection(("127.0.0.1",12345)); self.data=b""; self.lock=threading.Lock()
        threading.Thread(target=self.run, daemon=True).start(); self.s.sendall(f"LOGIN {name}\n".encode())
    def run(self):
        while True:
            try: d=self.s.recv(1<<16)
            except OSError: return
            if not d: return
            with self.lock: self.data+=d
    def text(self):
        with self.lock: return self.data.decode(errors="replace")
    def ask(self, line, expect, timeout):
        with self.lock: start=len(self.data)
        self.s.sendall((line+"\n").encode()); t=time.time()
        while time.time()-t < timeout:
            with self.lock:
                if expect.encode() in self.data[start:]: return time.time()-t
            time.sleep(.01)
        return None


# the slow client: tiny receive buffer, never reads
slow=socket.socket(); slow.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
slow.connect(("127.0.0.1",12345)); slow.sendall(b"LOGIN sloth\n")
a=Reader("alice"); b=Reader("bob"); c=Reader("carol")
time.sleep(.3); c.ask("NEW other","OPENED other",5)

big="x"*8000
def writer():
    for i in range(1200):
        try: a.s.sendall(f"INS 0 {i} {big}\n".encode())
        except OSError: return
wt=threading.Thread(target=writer, daemon=True); wt.start()

worst=0; froze=False
for i in range(30):
    lat=c.ask("WHO","USERS",3)
    if lat is None: froze=True; break
    worst=max(worst,lat); time.sleep(.2)
check("server keeps answering other users while a client stops reading", not froze, "no reply within 3s")
if not froze:
    check(f"worst reply time {worst*1000:.0f} ms is under 1 s", worst<1, worst)
    # How fast the server gets through the edits depends on the machine (a
    # ThreadSanitizer build on a CI runner is several times slower), so wait as
    # long as edits keep arriving rather than for a fixed time.
    def applied():
        with b.lock: return b.data.count(b" alice INS 0 ")
    def wait_while_progressing(cond, stall=30, cap=400):
        start=time.time(); last=-1; last_change=time.time()
        while not cond():
            n=applied()
            if n!=last: last, last_change = n, time.time()
            if time.time()-last_change > stall or time.time()-start > cap: return False
            time.sleep(.1)
        return True
    def left():
        with b.lock: return b"LEAVE sloth" in b.data
    gone=wait_while_progressing(left)
    check("the slow client was disconnected and others told", gone,
          f"no LEAVE sloth; {applied()} of 1200 edits had reached bob")
    done=wait_while_progressing(lambda: applied()==1200)
    check("all 1200 edits were applied and broadcast", done, f"only {applied()} of 1200 reached bob")
    if done:
        lat=a.ask("GET","DOC 1200 rev 1200\n",120)
        check("a 9.6 MB GET reply is not mistaken for slowness", lat is not None, a.text()[-200:])
srv.send_signal(signal.SIGINT)
try: out,_=srv.communicate(timeout=10)
except subprocess.TimeoutExpired:
    srv.kill(); out,_=srv.communicate(); out+="\n(server did not stop on Ctrl+C; killed)"
check("server stopped cleanly with no sanitizer reports", "Sanitizer" not in out and "killed" not in out, out[-1500:])
finish()

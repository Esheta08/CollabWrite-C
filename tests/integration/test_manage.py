"""Renaming, deleting and handing over documents: RENAME, DELETE, GIVE."""
from common import *
import atexit, socket, sqlite3, subprocess, time, signal, os, shutil, select, pty, fcntl, termios, struct
DB=SP+"/m.db"; DICT=SP+"/dict.txt"
shutil.copy("SourceCode/words.txt", DICT)
LOG=open(SP+"/server.log","w+")
srv=None
def start():
    global srv
    srv=subprocess.Popen([SERVER,"-P","-d",DB,"-w",DICT],stdout=LOG,stderr=subprocess.STDOUT)
    for _ in range(200):
        try: socket.create_connection(("127.0.0.1",12345)).close(); return
        except OSError: time.sleep(.05)
atexit.register(lambda: srv and srv.poll() is None and srv.kill())   # if a check raises
def stop(): srv.send_signal(signal.SIGINT); srv.wait(20)

class C:
    def __init__(self, login=None):
        self.s=socket.create_connection(("127.0.0.1",12345)); self.s.settimeout(20); self.buf=b""
        self.ask("")
        if login: assert self.ask("LOGIN "+login)[-1].startswith("WELCOME"), login
    def send(self, l): self.s.sendall((l+"\n").encode())
    def line(self):
        while b"\n" not in self.buf:
            d=self.s.recv(1<<16)
            if not d: raise EOFError
            self.buf+=d
        l,self.buf=self.buf.split(b"\n",1); return l.decode()
    def ask(self, cmd):
        """The answer to cmd, without what was waiting before; or with "", what was waiting."""
        if cmd: self.ask("")
        return self.ask_raw(cmd)
    def ask_raw(self, cmd):
        if cmd: self.send(cmd)
        self.send("SESSION !"); out=[]
        while True:
            l=self.line()
            if l.startswith("ERR session ids are"): return out
            out.append(l)
    def text(self):
        r=self.ask("GET"); return r[[i for i,l in enumerate(r) if l.startswith("DOC ")][-1]+1:]
    def close(self): self.s.close(); time.sleep(.3)

def rows(sql, *args):
    con=sqlite3.connect(DB); r=con.execute(sql, args).fetchall(); con.close(); return r

start()
pw="pass-word-1"
for n in ("ann","bob","cat"):
    c=C(); c.ask("LOGIN "+n); assert c.ask("REGISTER "+pw)==["REGISTERED "+n]; c.close()
ann=C("ann "+pw); bob=C("bob "+pw); cat=C("cat "+pw); guest=C()

# ---- RENAME ----
ann.ask("NEW notes"); ann.ask("INS 0 first line"); ann.ask("SNAP v1"); ann.ask("SHARE bob edit")
bob.ask("OPEN notes"); bob.ask("INS 1 bob's line")
check("only the owner can rename", bob.ask("RENAME mine")==["ERR only the owner of 'notes' can do that"])
check("not to a bad name", ann.ask("RENAME no/slash")[0].startswith("ERR document names are"))
check("not to a name that is taken", ann.ask("RENAME default")==["ERR there is already a document called 'default'"])
check("RENAME tells everyone in the document", ann.ask("RENAME plans")==["RENAMED notes plans"] and bob.ask("")==["RENAMED notes plans"])
check("the old name is free, the new one opens the same document",
      cat.ask("OPEN notes")[0].startswith("ERR no such document") and bob.ask("OPEN plans")[0]=="OPENED plans rev 2" and
      bob.text()==["first line","bob's line"], (cat.ask("OPEN notes"), bob.ask("OPEN plans")))
check("everything goes with it: history, versions, sharing",
      any("bob" in l for l in bob.ask("HISTORY")) and any("v1" in l for l in bob.ask("VERSIONS")) and
      "bob edit" in ann.ask("SHARES"))
bob.ask("UNDO")
check("... and undo histories", bob.ask("REDO")[-1].endswith("INS 1 bob's line"), bob.ask("GET"))
check("LIST shows the new name", any(l.startswith("plans ") for l in ann.ask("LIST")) and not any(l.startswith("notes ") for l in ann.ask("LIST")))
check("renaming to its own name is refused", ann.ask("RENAME plans")==["ERR there is already a document called 'plans'"])
guest.ask("NEW open-doc")
check("a document nobody owns can't be renamed (CLAIM it first)", guest.ask("RENAME other")==["ERR only the owner of 'open-doc' can do that"])
check("nor the default document", C().ask("OPEN default") and C().ask("RENAME x")==["ERR only the owner of 'default' can do that"])

# ---- GIVE ----
check("only the owner can give a document away", bob.ask("GIVE bob")==["ERR only the owner of 'plans' can do that"])
check("not to a name without a password", ann.ask("GIVE nobody")==["ERR 'nobody' has no password yet: they need to REGISTER first"])
check("not to yourself", ann.ask("GIVE ann")==["ERR 'plans' is already yours"])
r=ann.ask("GIVE bob")
check("GIVE: the old owner may still edit, the new one is told", r==["GAVE plans bob","ACCESS edit plans"] and bob.ask("")==["ACCESS owner plans"], r)
check("... in the database too", rows("SELECT owner FROM documents WHERE name='plans'")==[("bob",)] and
      sorted(rows("SELECT user, level FROM shares WHERE doc_id=(SELECT id FROM documents WHERE name='plans')"))==[("ann",2)])
check("the old owner can edit but no longer share", ann.ask("INS 0 still mine to edit")[0].startswith("APPLY") and
      ann.ask("SHARE cat read")==["ERR only the owner of 'plans' can do that"])
check("the new owner can share", bob.ask("SHARE cat read")==["SHARED plans cat read"])
stop(); start()
ann=C("ann "+pw); bob=C("bob "+pw); cat=C("cat "+pw)
check("after a restart: name, owner and shares kept",
      bob.ask("OPEN plans")[-1]=="ACCESS owner plans" and ann.ask("OPEN plans")[-1]=="ACCESS edit plans" and
      cat.ask("OPEN plans")[-1]=="ACCESS read plans")

# ---- DELETE ----
check("only the owner can delete", ann.ask("DELETE plans")==["ERR only the owner of 'plans' can do that"])
check("the document must be named", bob.ask("DELETE")[0].startswith("ERR usage: DELETE <name of the open document>") and
      bob.ask("DELETE other")[0].startswith("ERR usage: DELETE"))
doc_id=rows("SELECT id FROM documents WHERE name='plans'")[0][0]
r=bob.ask("DELETE plans")
check("DELETE: the owner is moved to the default document", r[0]=="DELETED plans bob" and r[1].startswith("OPENED default"), r)
check("everyone else in it is told", ann.ask("")==["DELETED plans bob"] and cat.ask("")==["DELETED plans bob"])
check("... and can do nothing more with it", ann.ask("INS 0 x")==["ERR no access to 'plans'"] and
      cat.ask("GET")==["ERR no access to 'plans'"] and ann.ask("UNDO")==["ERR no access to 'plans'"])
check("it is gone", ann.ask("OPEN plans")[0].startswith("ERR no such document") and
      not any(l.startswith("plans ") for l in ann.ask("LIST")))
check("with everything that belonged to it",
      all(rows(f"SELECT count(*) FROM {t} WHERE doc_id=?", doc_id)==[(0,)] for t in ("lines","operations","versions","shares","undo_entries")))
r=ann.ask("NEW plans")
check("the name can be used again, for a new empty document of the new owner",
      r[0].startswith("OPENED plans rev 0") and r[-1]=="ACCESS owner plans" and ann.ask("UNDO")==["ERR nothing to undo"] and
      ann.ask("VERSIONS")==["VERSIONS 0"], (r, ann.ask("VERSIONS")))
check("someone who had the old one open can open the new one only if allowed", cat.ask("OPEN plans")==["ERR no access to 'plans'"])
check("the default document can't be deleted", C().ask("DELETE default")==["ERR only the owner of 'default' can do that"])

# ---- deleting while others type ----
ann.ask("SHARE bob edit"); bob.ask("OPEN plans")
for i in range(30): bob.send(f"INS 0 line {i}")
ann.ask("DELETE plans"); time.sleep(.5)
got=bob.ask("")
check("edits racing a DELETE are applied before it or refused", "DELETED plans ann" in got and
      all(l.startswith("APPLY") for l in got[:got.index("DELETED plans ann")]) and
      all(l=="ERR no access to 'plans'" for l in got[got.index("DELETED plans ann")+1:]), got[-5:])
check("and nothing of it is left in the database", rows("SELECT count(*) FROM documents WHERE name='plans'")==[(0,)])

# ---- the editor ----
class Ed:
    def __init__(self, *argv):
        self.pid,self.fd=pty.fork()
        if self.pid==0: os.environ["TERM"]="xterm"; exe=os.path.abspath("editor"); os.chdir(SP); os.execv(exe,["editor","-P",*argv])
        fcntl.ioctl(self.fd,termios.TIOCSWINSZ,struct.pack("HHHH",24,150,0,0)); self.out=b""
    def pump(self,t=.3):
        end=time.time()+t
        while time.time()<end:
            if select.select([self.fd],[],[],.05)[0]:
                try: self.out+=os.read(self.fd,65536)
                except OSError: return
    def wait(self,what,t=30):
        end=time.time()+t
        while what not in self.out and time.time()<end: self.pump(.1)
        ok=what in self.out
        if ok: self.out=b""
        return ok
    def keys(self,s,t=.4): os.write(self.fd,s.encode()); self.pump(t)
    def close(self): os.kill(self.pid,9); os.waitpid(self.pid,0); os.close(self.fd); time.sleep(.3)
def text_of(c, want, t=20):
    end=time.time()+t
    while True:
        r=c.text()
        if want(r) or time.time()>end: return r
        e.pump(.1)

ann.ask("NEW story"); ann.ask("INS 0 once upon a time"); ann.ask("SHARE bob edit"); bob.close()
e=Ed("127.0.0.1","bob","story"); e.wait(b"Password for bob"); e.keys(pw+"\r")
check("editor: opens the document", e.wait(b"can edit"), e.out[-300:])
ann.ask("RENAME tale")
check("editor: told about the new name", e.wait(b"'story' is now called 'tale'"), e.out[-300:])
e.keys("X"); check("editor: goes on editing it", text_of(ann, lambda r: r==["Xonce upon a time"])==["Xonce upon a time"])
# reconnecting after a rename opens it by its new name
e.out=b""; srv.send_signal(signal.SIGKILL); srv.wait(); e.wait(b"OFFLINE"); e.keys("Y"); start()
ann=C("ann "+pw); ann.ask("OPEN tale")
check("editor: reconnects to the renamed document", text_of(ann, lambda r: r==["XYonce upon a time"])==["XYonce upon a time"], ann.text())
# deleted while it has unsent changes (in the database, while the server is down)
e.out=b""; srv.send_signal(signal.SIGKILL); srv.wait(); e.wait(b"OFFLINE"); e.keys("Z")
con=sqlite3.connect(DB); con.execute("PRAGMA foreign_keys=ON"); con.execute("DELETE FROM documents WHERE name='tale'"); con.commit(); con.close()
start()
check("editor: a document deleted while offline is reported, the copy kept",
      e.wait(b"no longer on the server", 40), e.out[-500:])
e.close()
ann=C("ann "+pw); ann.ask("NEW tale2"); ann.ask("INS 0 short"); ann.ask("SHARE bob edit")
e=Ed("127.0.0.1","bob","tale2"); e.wait(b"Password for bob"); e.keys(pw+"\r"); e.wait(b"can edit")
ann.ask("DELETE tale2")
check("editor: told who deleted it", e.wait(b"'tale2' was deleted by ann"), e.out[-500:])
time.sleep(1); e.keys("moved on")
x=C(); check("editor: and goes on in the default document", text_of(x, lambda r: any("moved on" in l for l in r))[:1] and
             any("moved on" in l for l in x.text()), x.text())
e.close(); x.close()
stop()
LOG.seek(0); log=LOG.read()
check("the server logged renames and deletes", "ann renamed 'notes' to 'plans'" in log and "bob deleted 'plans'" in log)
check("no sanitizer or storage errors", "Sanitizer" not in log and "[STORAGE]" not in log, log[-1500:])
finish()

"""Owners and sharing: who can open, read and change a document, also when it changes while they have it open."""
from common import *
import atexit, socket, sqlite3, subprocess, time, signal, os, shutil, select, pty, fcntl, termios, struct, threading
DB=SP+"/a.db"; DICT=SP+"/dict.txt"
shutil.copy("SourceCode/words.txt", DICT)
LOG=open(SP+"/server.log","w+")
srv=None
def start():
    global srv
    srv=subprocess.Popen([SERVER,"-P","-d",DB,"-w",DICT],stdout=LOG,stderr=subprocess.STDOUT)
    for _ in range(200):
        try: socket.create_connection(("127.0.0.1",12345)).close(); return
        except OSError: time.sleep(.05)
atexit.register(lambda: srv and srv.kill())        # if a check raises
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
        """Everything received up to the answer of a marker command sent after cmd."""
        if cmd: self.send(cmd)
        self.send("SESSION !"); out=[]
        while True:
            l=self.line()
            if l.startswith("ERR session ids are"): return out
            out.append(l)
    def close(self): self.s.close(); time.sleep(.3)

start()
pw="pass-word-1"
for n in ("ann","bob","cat"):
    x=C(); x.ask("LOGIN "+n); x.ask("REGISTER "+pw); x.close()
ann=C("ann "+pw); bob=C("bob "+pw); cat=C("cat "+pw); gus=C("gus")
NO="ERR no access to 'diary'"; RO="ERR you can only read 'diary'"

# ---- private at first ----
r=ann.ask("NEW diary"); check("NEW by a name with a password: theirs", r==["OPENED diary rev 0","DOC 0 rev 0","ACCESS owner diary"], r)
ann.ask("INS 0 dear zyzzyvaland")
check("others can't open it", bob.ask("OPEN diary")==[NO] and gus.ask("OPEN diary")==[NO])
check("and stay where they were", bob.ask("WHO")[0].startswith("USERS ") and "gus line 0" in bob.ask("WHO"))
check("nor see it in LIST", not any("diary" in l for x in (bob,gus) for l in x.ask("LIST")))
check("the owner does", "diary 1 lines, rev 1, owner ann" in ann.ask("LIST"))
check("its words are not suggested to others", "zyzzyvaland" not in "".join(bob.ask("AUTOCOMPLETE zyzzyvala")) and "zyzzyvaland" not in open(DICT).read())
r=ann.ask("SHARES"); check("SHARES", r==["SHARES 2","ann owner","everyone none"], r)
r=gus.ask("NEW open"); check("NEW by others: open to everyone", r==["OPENED open rev 0","DOC 0 rev 0"] and "open 0 lines, rev 0" in cat.ask("LIST"), r)

# ---- sharing ----
check("only with names that have a password", ann.ask("SHARE gus read")==["ERR 'gus' has no password yet: they need to REGISTER first"])
check("bad SHARE refused", all(ann.ask(x)==["ERR usage: SHARE <user|everyone> <none|read|edit>"] for x in ("SHARE","SHARE bob","SHARE bob owner","SHARE bob read x")))
check("not with yourself", ann.ask("SHARE ann none")==["ERR you are the owner"])
check("SHARE read", ann.ask("SHARE bob read")==["SHARED diary bob read"])
r=bob.ask("OPEN diary"); check("a reader can open it", r==["OPENED diary rev 1","DOC 1 rev 1","dear zyzzyvaland","ACCESS read diary"], r)
check("and see it in LIST", any(l.startswith("diary ") for l in bob.ask("LIST")))
ann.ask("SNAP one")
READ=["GET","WHO","CURSOR 0","BLAME","HISTORY","VERSIONS","DIFF v1","SHARES","RESUME"]
bob.ask("SESSION b1")
check("readers can use the commands that read", not any(l.startswith("ERR") for c in READ for l in bob.ask(c)), [bob.ask(c) for c in READ])
EDITS=["INS 0 x","UPD 0 x","DEL 0","CINS 0 0 x","CDEL 0 0","SPLIT 0 1","JOIN 0"]
OTHER=["UNDO","REDO","SNAP mine","RESTORE v1"]
r=[bob.ask(c) for c in EDITS+OTHER]; check("but none that change it", all(x[-1]==RO for x in r), r)
r=[bob.ask("@1 "+c)[-1] for c in EDITS]; check("@rev edits get a CONFLICT", all(l.startswith("CONFLICT dropped ") and l.endswith("you can't edit this document") for l in r), r)
check("nor share it", bob.ask("SHARE cat read")==["ERR only the owner of 'diary' can do that"] and bob.ask("CLAIM")==["ERR 'diary' already belongs to ann"])
check("nothing was changed", ann.ask("GET")[-2:]==["DOC 1 rev 1","dear zyzzyvaland"], ann.ask("GET"))
ann.ask("SHARE bob edit"); r=bob.ask_raw("CINS 0 0 My ")
check("SHARE edit takes effect at once, and is announced", r[-2:]==["ACCESS edit diary","APPLY 2 bob CINS 0 0 My "], r)

# ---- shut out while it is open ----
ann.ask(""); r=ann.ask("SHARE bob none"); check("the room sees them leave", r==["LEAVE bob","SHARED diary bob none"], r)
ann.ask("INS 1 about bob"); r=bob.ask(""); check("SHARE none: told, and nothing more arrives", r==["ACCESS none diary"], r)
r=[bob.ask(c) for c in READ+EDITS+OTHER+["PRINT"]]; check("no command works on it any more", all(x==[NO] for x in r), r)
r=bob.ask("@3 INS 0 x"); check("nor an @rev edit", r[0].startswith("CONFLICT dropped"), r)
r=ann.ask("WHO"); check("not listed by WHO", r==["USERS 1","ann line 1 (you)"], r)
check("can't come back", bob.ask("OPEN diary")==[NO])
r=bob.ask("OPEN open"); check("other documents still open", r[0]=="OPENED open rev 0" and "JOIN bob" in gus.ask(""), r)
check("no second LEAVE", ann.ask("")==[])

# ---- everyone ----
ann.ask("SHARE everyone read"); check("everyone may read: guests too", gus.ask("OPEN diary")[-1]=="ACCESS read diary" and gus.ask("DEL 0")==[RO])
ann.ask("SHARE cat edit"); check("the better of both counts", cat.ask("OPEN diary")[-1]=="ACCESS edit diary" and "ERR" not in cat.ask("INS 0 hi cat")[0])
r=ann.ask("SHARES"); check("SHARES lists them", r[-4:]==["SHARES 3","ann owner","everyone read","cat edit"], r)
ann.ask("SHARE everyone none"); check("guests shut out, cat not", "ACCESS none diary" in gus.ask("") and not any("ACCESS" in l for l in cat.ask("")))

# ---- names ----
r=cat.ask("LOGIN tom"); check("changing to a name without access shuts you out", r[-2:]==["WELCOME tom","ACCESS none diary"] and cat.ask("GET")==[NO], r)
cat.ask("LOGIN cat "+pw); check("and logging in again lets you in", cat.ask("OPEN diary")[-1]=="ACCESS edit diary")
check("'everyone' can't be a user", gus.ask("LOGIN everyone x")==["ERR 'everyone' can't be a user name"])
cat.close(); ann.ask("")
ann.close(); eve=C(); check("the owner's name needs the password", eve.ask("LOGIN ann")==["ERR password needed for 'ann'"] and eve.ask("OPEN diary")==[NO]); eve.close()

# ---- CLAIM ----
gus.ask("OPEN open"); gus.ask("INS 0 free")
check("CLAIM needs a password", gus.ask("CLAIM")[0].startswith("ERR only names with a password"))
r=bob.ask("CLAIM"); check("CLAIM", r[-2:]==["CLAIMED open","ACCESS owner open"], r)
check("others keep their access until it is changed", not any(l.startswith("ERR") for l in gus.ask("INS 0 still")))
bob.ask("SHARE everyone none"); check("then not", "ACCESS none open" in gus.ask(""))
bob.ask("OPEN default"); check("'default' belongs to everyone", bob.ask("CLAIM")==["ERR 'default' belongs to everyone"])

# ---- restart ----
bob.close(); gus.close(); stop(); start()
ann=C("ann "+pw); bob=C("bob "+pw); cat=C("cat "+pw)
check("kept after a restart", ann.ask("OPEN diary")[-1]=="ACCESS owner diary" and bob.ask("OPEN diary")==[NO] and cat.ask("OPEN diary")[-1]=="ACCESS edit diary")

# ---- revoking while someone edits as fast as they can ----
bad=[]
for i in range(15):
    ann.ask("SHARE bob edit"); bob.ask("OPEN diary")
    def flood():
        for j in range(150): bob.send(f"INS 0 r{i}-{j}")
    t=threading.Thread(target=flood); t.start(); time.sleep(.004*(i%5))
    got=ann.ask("SHARE bob none"); k=got.index("SHARED diary bob none")
    after=[l for l in got[k:] if " bob " in l and l.startswith("APPLY")]
    t.join(); mine=bob.ask(""); later=ann.ask("")
    if "ACCESS none diary" in mine: after+=[l for l in mine[mine.index("ACCESS none diary"):] if l.startswith("APPLY")]
    else: after.append("bob not told")
    bad+=after+[l for l in later if l.startswith("APPLY")]
check("no edit gets through after SHARE none", bad==[], bad[:5])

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
def text(c, t=20, want=None):
    end=time.time()+t
    while True:
        r=c.ask("GET"); r=r[[i for i,l in enumerate(r) if l.startswith("DOC ")][-1]+1:]
        if want is None or want(r) or time.time()>end: return r
        for e in eds: e.pump(.1)
eds=[]
ann.close(); e=Ed("127.0.0.1","ann","plans"); eds.append(e)
check("editor: asks for the password", e.wait(b"Password for ann")); e.keys(pw+"\r")
check("editor: a new document waits for the password, and is private", e.wait(b"yours and private"), e.out[-500:])
check("editor: really", bob.ask("OPEN plans")==["ERR no access to 'plans'"])
e.keys("our plans"); e.keys("\x10"); e.keys("SHARE bob edit\r"); check("editor: SHARE", e.wait(b"SHARED plans bob edit"))
check("shared", bob.ask("OPEN plans")[-1]=="ACCESS edit plans" and text(bob,want=lambda r:r==["our plans"])==["our plans"])
bob.close(); b=Ed("127.0.0.1","bob","plans"); eds.append(b)
b.wait(b"Password for bob"); b.keys(pw+"\r"); check("editor: opens a shared document after the password", b.wait(b"can edit"), b.out[-500:])
b.keys("B"); e.keys("\x10"); e.keys("SHARE bob read\r"); check("editor: told about read only", b.wait(b"READ ONLY"), b.out[-500:])
b.out=b""; b.keys("nope\x0b\r"); check("editor: typing refused", b"this document" in b.out, b.out[-300:])      # (only the changed part is redrawn)
cat.ask("LOGIN tom"); e.keys("\x10"); e.keys("SHARE cat edit\r"); e.wait(b"SHARED plans cat edit"); cat.ask("LOGIN cat "+pw); cat.ask("OPEN plans")
check("editor: nothing changed", text(cat)==["Bour plans"], text(cat))
e.keys("\x10"); e.keys("SHARE bob edit\r"); check("editor: can edit again", b.wait(b"can edit")); b.keys("b")
check("editor: and does", text(cat,want=lambda r:r==["Bbour plans"])==["Bbour plans"], text(cat))

# access lowered while bob types offline
b.out=b""; srv.send_signal(signal.SIGKILL); srv.wait(); b.wait(b"OFFLINE"); b.keys("typed offline")
con=sqlite3.connect(DB); con.execute("UPDATE shares SET level=1 WHERE user='bob' AND doc_id=(SELECT id FROM documents WHERE name='plans')"); con.commit(); con.close(); start()
check("editor: unsent changes refused on return, and saved to a file", b.wait(b"plans.unsent-1.txt",40), b.out[-500:])
f=SP+"/plans.unsent-1.txt"
check("editor: the file has them, for this user only", os.path.exists(f) and open(f).read()=="Bbtyped offlineour plans\n" and os.stat(f).st_mode&0o777==0o600)
cat=C("cat "+pw); cat.ask("OPEN plans"); check("editor: the document doesn't", text(cat)==["Bbour plans"], text(cat))
check("editor: ann is back as owner", e.wait(b"ann") and text(cat) and any(l.startswith("ann ") for l in (time.sleep(12),cat.ask("WHO"))[1]))
e.pump(1); e.out=b""; e.keys("\x10"); e.keys("SHARE bob none\r"); check("editor: told about losing access", b.wait(b"no longer have access"), b.out[-500:])
b.keys("\x10"); b.keys("OPEN default\r"); b.out=b""; b.pump(); b.keys("ok"); b.close()
x=C(); check("editor: can go on elsewhere", any("ok" in l for l in x.ask("GET")), x.ask("GET")); x.close()
e.close(); cat.close(); stop()

# ---- upgrade from v6: existing documents stay open ----
con=sqlite3.connect(DB); con.executescript("DROP TABLE shares; ALTER TABLE documents DROP COLUMN owner; ALTER TABLE documents DROP COLUMN everyone; PRAGMA user_version=6;"); con.close()
start(); g=C("gil"); r=g.ask("OPEN diary"); r2=g.ask("INS 0 mine too"); check("v6 database: documents stay open to everyone", r[0].startswith("OPENED diary") and "APPLY" in r2[0], (r[:2],r2)); g.close(); stop()
LOG.seek(0); log=LOG.read()
check("upgrade logged", "from v6 to v7" in log)
check("no sanitizer or storage errors", "Sanitizer" not in log and "[STORAGE] " not in log.replace("[STORAGE] Upgraded",""), log[-1500:])
finish()

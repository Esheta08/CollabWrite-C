"""Undo and redo: each user's own changes, kept in step with everyone else's, and kept over a restart."""
from common import *
import atexit, socket, sqlite3, subprocess, time, signal, os, shutil, random
DB=SP+"/u.db"; DICT=SP+"/dict.txt"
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
def crash(): srv.kill(); srv.wait(20)

class C:
    """ask() returns the lines that answer one command (and what came before it)."""
    def __init__(self, login=None, doc=None):
        self.s=socket.create_connection(("127.0.0.1",12345)); self.s.settimeout(20); self.buf=b""
        self.ask("")
        if login: self.ask("LOGIN "+login)
        if doc: self.ask("OPEN "+doc)
    def line(self):
        while b"\n" not in self.buf:
            d=self.s.recv(1<<16)
            if not d: raise EOFError
            self.buf+=d
        l,self.buf=self.buf.split(b"\n",1); return l.decode()
    def ask(self, cmd):
        if cmd: self.s.sendall((cmd+"\n").encode())
        self.s.sendall(b"SESSION !\n"); out=[]
        while True:
            l=self.line()
            if l.startswith("ERR session ids are"): return out
            out.append(l)
    def say(self, cmd):
        """The answer to cmd only."""
        self.ask(""); return self.ask(cmd)
    def text(self):
        r=self.say("GET"); return r[[i for i,l in enumerate(r) if l.startswith("DOC ")][-1]+1:]
    def type(self, line, col, s):
        for i,ch in enumerate(s): self.ask(f"CINS {line} {col+i} {ch}")
    def close(self): self.s.close()

def applies(r): return [l.split(" ",2)[2] for l in r if l.startswith("APPLY")]

start()
a=C("ann"); b=C("bob")

# ---- each user undoes their own changes ----
a.ask("NEW one"); b.ask("OPEN one")
a.ask("INS 0 ann first"); b.ask("INS 1 bob line"); a.ask("INS 2 ann second")
r=b.say("UNDO")
check("UNDO undoes your own last change, not someone else's later one", applies(r)==["bob DEL 1"] and a.text()==["ann first","ann second"], (r, a.text()))
check("... and then there is nothing more of yours", b.say("UNDO")==["ERR nothing to undo"])
r=a.say("UNDO"); check("the other user's UNDO undoes theirs", applies(r)==["ann DEL 1"] and a.text()==["ann first"], (r, a.text()))
r=b.say("REDO"); check("REDO puts yours back", applies(r)==["bob INS 1 bob line"] and a.text()==["ann first","bob line"], (r, a.text()))
r=a.say("REDO"); check("... and theirs, where it belongs now", a.text()==["ann first","bob line","ann second"], (r, a.text()))
a.ask("INS 0 new"); check("a new change of your own ends redoing", a.say("REDO")==["ERR nothing to redo"])
a.ask("UNDO")

# ---- positions move with other people's changes ----
a.ask("NEW two"); b.ask("OPEN two")
for i in range(3): a.ask(f"INS {i} line {i}")
a.ask("UPD 1 ann changed this")
b.ask("INS 0 bob top 1"); b.ask("INS 0 bob top 2"); b.ask("DEL 4")
r=a.say("UNDO")
check("UNDO finds your line where it is now", applies(r)==["ann UPD 3 line 1"] and a.text()==["bob top 2","bob top 1","line 0","line 1"], (r, a.text()))
b.ask("UPD 2 bob was here")       # bob changes 'line 0', which ann inserted
r=a.say("UNDO")                     # ann's INS 2 ('line 2') went with bob's DEL: on to her INS 1
check("a change whose line someone deleted is left out", a.text()==["bob top 2","bob top 1","bob was here"] and applies(r)==["ann DEL 3"], (r, a.text()))
r=a.say("UNDO")
check("a change whose text someone changed since is not undone, and you are told",
      r and r[0].startswith("ERR can't undo your last change: that line has been changed since") and a.text()[2]=="bob was here", r)
check("... it is left out, so the next UNDO goes on with the one before", a.say("UNDO")==["ERR nothing to undo"])

# ---- typing and deleting ----
a.ask("NEW three"); b.ask("OPEN three"); a.ask("INS 0 x"); a.ask("INS 1 y")
a.type(0, 1, " hello world")
r=a.say("UNDO")
check("UNDO takes back a word of typing at a time", a.text()[0]=="x hello" and applies(r)==["ann CDEL 0 7"]*6, (a.text(), r))
r=a.say("UNDO"); check("... then the word before", a.text()[0]=="x", (a.text(), r))
r=a.say("REDO"); check("REDO types it again in one go", applies(r)==["ann CINS 0 1  hello"] and a.text()[0]=="x hello", (r, a.text()))
a.ask("UNDO")
a.type(0, 1, "abcdef")
for c in (6,5,4): a.ask(f"CDEL 0 {c}")          # Backspace three times: "xab"
a.ask("CDEL 0 1"); a.ask("CDEL 0 1")            # Delete twice: "xc"
check("(typing and deleting set up)", a.text()[0]=="xc", a.text())
r=a.say("UNDO"); check("UNDO puts back a run of Delete presses in one go", a.text()[0]=="xabc", (a.text(), r))
r=a.say("UNDO"); check("... and a run of Backspaces", a.text()[0]=="xabcdef", (a.text(), r))
b.type(0, 0, "BOB ")                              # bob types before ann's text, on the same line
r=a.say("UNDO")
check("UNDO of typing finds it after someone typed before it on the same line", a.text()[0]=="BOB x" and applies(r)==["ann CDEL 0 5"]*6, (a.text(), r))
b.type(1, 1, "12"); a.type(1, 1, "ab")            # both type on line 1
r=b.say("UNDO"); check("both typing on one line, each undoes their own", a.text()[1]=="yab", (a.text(), r))

# ---- splitting and joining ----
a.ask("NEW four"); b.ask("OPEN four"); a.ask("INS 0 hello world"); a.ask("SPLIT 0 5")
b.ask("INS 0 bob above")
r=a.say("UNDO"); check("UNDO of Enter joins the lines again, wherever they are", a.text()==["bob above","hello world"] and applies(r)==["ann JOIN 1 5"], (a.text(), r))
r=a.say("REDO"); check("REDO splits them again", a.text()==["bob above","hello"," world"], (a.text(), r))
a.ask("JOIN 1"); b.ask("INS 0 bob again")
r=a.say("UNDO"); check("UNDO of a join splits again", a.text()==["bob again","bob above","hello"," world"], (a.text(), r))

# ---- the limit ----
a.ask("NEW five")
for i in range(105): a.ask(f"INS {i} l{i}")
n=0
while not a.say("UNDO")[0].startswith("ERR nothing"): n+=1
check(f"each user can undo their last {100} changes", n==100 and len(a.text())==5, (n, len(a.text())))

# ---- kept over a restart ----
a.ask("NEW six"); b.ask("OPEN six"); a.ask("INS 0 ann line"); b.ask("INS 0 bob line"); a.ask("UPD 1 ann changed")
g=C(); g.ask("OPEN six"); g.ask("INS 0 guest line"); g.close()
a.close(); b.close(); stop(); start()
a=C("ann","six"); r=a.say("UNDO")
check("after a restart, UNDO still knows your changes", applies(r)==["ann UPD 2 ann line"], r)
g=C(); g.ask("OPEN six"); check("guests' changes are not kept", g.say("UNDO")==["ERR nothing to undo"]); g.close()
b=C("bob","six"); b.ask("INS 0 bob after restart"); a.close(); b.close()
crash(); start()
a=C("ann","six"); r=a.say("UNDO")
check("after a crash, positions are brought up to date from the change log", applies(r)==["ann DEL 3"], (r, a.text()))
r=a.say("REDO"); check("... and REDO too", a.text()[-1]=="ann line", (r, a.text()))
a.close()

# ---- RESTORE starts everyone's history afresh ----
a=C("ann","six"); a.ask("SNAP"); a.ask("INS 0 more"); a.ask("RESTORE 1")
check("RESTORE clears undo histories", a.say("UNDO")==["ERR nothing to undo"])
a.close()

# ---- many users, random edits, undo and redo: memory and database agree ----
a=C("ann"); a.ask("NEW fuzz"); a.close()
users=[C(n,"fuzz") for n in ("u1","u2","u3")]
rnd=random.Random(5)
for i in range(600):
    u=rnd.choice(users); n=len(u.text()) if i%25==0 else None
    k=rnd.random()
    if k<.25: u.ask(f"INS 0 {i}")
    elif k<.35: u.ask("DEL 0")
    elif k<.45: u.ask(f"UPD 0 u{i}")
    elif k<.6: u.ask(f"CINS 0 0 c")
    elif k<.65: u.ask("CDEL 0 0")
    elif k<.7: u.ask("SPLIT 0 1")
    elif k<.75: u.ask("JOIN 0")
    elif k<.9: u.ask("UNDO")
    else: u.ask("REDO")
mem=users[0].text()
con=sqlite3.connect(DB); disk=[t for (t,) in con.execute("SELECT text FROM lines WHERE doc_id=(SELECT id FROM documents WHERE name='fuzz') ORDER BY line_no")]; con.close()
check("600 random edits, undos and redos by 3 users: memory == database", mem==disk, (mem[:5], disk[:5]))
for u in users: u.close()
stop()

# ---- upgrade from v7 keeps owners and shares ----
con=sqlite3.connect(DB); con.execute("UPDATE documents SET owner='ann', everyone=0 WHERE name='six'")
con.executescript("DROP TABLE undo_entries; PRAGMA user_version=7;"); con.close()
pos=LOG.seek(0,2); start(); stop(); LOG.seek(pos); out=LOG.read()
con=sqlite3.connect(DB); v=con.execute("PRAGMA user_version").fetchone()[0]; own=con.execute("SELECT owner, everyone FROM documents WHERE name='six'").fetchone(); con.close()
check("v7 database: upgraded, owners kept", "from v7 to v8" in out and v==8 and own==("ann",0), (out[-300:], v, own))

LOG.seek(0); log=LOG.read()
check("no sanitizer or storage errors", "Sanitizer" not in log and "[STORAGE] " not in log.replace("[STORAGE] Upgraded",""), log[-1500:])
finish()

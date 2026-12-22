"""Revisions and conflicting edits (@rev, simplified OT): ACK, CONFLICT, concurrent actors, restart."""
from common import *
import socket, subprocess, time, sys, signal, sqlite3, os, threading, random, shutil, re
DB=SP+"/o.db"
def rmdb(p):
    for f in (p, p+"-wal", p+"-shm"):
        if os.path.exists(f): os.remove(f)
rmdb(DB); shutil.copy("SourceCode/words.txt", SP+"/dict.txt")
srv=None; logs=[]
def start():
    global srv
    srv=subprocess.Popen([SERVER,"-P","-d",DB,"-w",SP+"/dict.txt"],stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True)
    for _ in range(100):
        try: socket.create_connection(("127.0.0.1",12345)).close(); time.sleep(.2); return
        except OSError: time.sleep(.1)
def stop():
    srv.send_signal(signal.SIGINT); out,_=srv.communicate(timeout=10); logs.append(out); return out

class Conn:
    """Line-oriented connection; a background thread keeps reading so the
    server never blocks on us."""
    def __init__(self, name=None):
        self.s=socket.create_connection(("127.0.0.1",12345)); self.lines=[]; self.cv=threading.Condition(); self.pos=0
        threading.Thread(target=self._reader, daemon=True).start()
        if name: self.cmd(f"LOGIN {name}")
    def _reader(self):
        buf=""
        while True:
            try: d=self.s.recv(1<<16)
            except OSError: return
            if not d: return
            buf+=d.decode()
            with self.cv:
                while "\n" in buf:
                    l,buf=buf.split("\n",1); self.lines.append(l)
                self.cv.notify_all()
    def wait_for(self, pred, timeout=10):
        end=time.time()+timeout
        with self.cv:
            while True:
                while self.pos < len(self.lines):
                    l=self.lines[self.pos]; self.pos+=1
                    if pred(l): return l, self.pos-1
                if not self.cv.wait(max(0,end-time.time())) and time.time()>=end: raise TimeoutError
    def send(self, line): self.s.sendall((line+"\n").encode())
    def cmd(self, line):
        """Reply lines of one command (up to the marker command's reply)."""
        with self.cv: start=len(self.lines); self.pos=len(self.lines)
        self.send(line); self.send("CURSOR x")
        _, i = self.wait_for(lambda l: l=="ERR usage: CURSOR <line>")
        return self.lines[start:i]
    def get(self):
        with self.cv: self.pos=len(self.lines)
        self.send("GET")
        hdr, i = self.wait_for(lambda l: l.startswith("DOC "))
        n, rev = int(hdr.split()[1]), int(hdr.split()[3])
        end=time.time()+10
        while True:
            with self.cv:
                if len(self.lines) >= i+1+n: return rev, self.lines[i+1:i+1+n]
            time.sleep(.005)
            if time.time()>end: raise TimeoutError
    def close(self): self.s.close()


start()
a=Conn("alice"); b=Conn("bob")
for t in ("zero","one","two"): a.cmd("INS %d %s" % (["zero","one","two"].index(t), t))
r0,lines=a.get(); check("GET has rev", r0==3 and lines==["zero","one","two"], (r0,lines))
try: b.wait_for(lambda l: l=="APPLY 3 alice INS 2 two", timeout=10); got=True
except TimeoutError: got=False
check("APPLY carries rev", got, b.lines[-5:])

# README example: Bob deletes line 0; Alice still on rev 3 updates line 2 -> becomes line 1
b.cmd("DEL 0")
r=a.cmd(f"@{r0} UPD 2 hello"); check("stale UPD shifted up (sender gets ACK, not its own APPLY)", "ACK 5 UPD 1" in r and not any(l.startswith("APPLY 5") for l in r), r)
check("text after shift", a.get()[1]==["one","hello"])
# drop: bob deletes 'one' (line 0); alice at rev 5 tries to update line 0
r5=5; b.cmd("DEL 0")
r=a.cmd(f"@{r5} UPD 0 lost"); check("UPD of deleted line dropped", any(l.startswith("CONFLICT dropped UPD 0 @5: that line was deleted by bob at rev 6") for l in r), r)
r=a.cmd(f"@{r5} DEL 0"); check("DEL of deleted line dropped", any(l.startswith("CONFLICT dropped DEL 0") for l in r), r)
check("dropped edits changed nothing", a.get()==(6,["hello"]))
# overwrite: both update line 0 from rev 6
b.cmd("@6 UPD 0 bob-text"); r=a.cmd("@6 UPD 0 alice-text")
check("concurrent UPD: later wins, reported", any(l.startswith("CONFLICT overwrote line 0 @6: it was also changed by bob at rev 7") for l in r) and a.get()[1]==["alice-text"], r)
# insert tie: both insert at line 0 from rev 8
b.cmd("@8 INS 0 B"); a.cmd("@8 INS 0 A")
check("concurrent INS at same line: both kept", a.get()[1]==["B","A","alice-text"], a.get())
# errors
cur=a.get()[0]
check("future rev refused", any("is newer than the document" in l for l in a.cmd(f"@{cur+5} INS 0 x")))
for bad in ("@x INS 0 y","@3 GET","@ INS 0 y","@3INS 0 y"):
    if not any(l.startswith("ERR usage: @<rev>") for l in a.cmd(bad)): check("bad @ syntax "+bad, False, a.cmd(bad))
check("position still validated after adjusting", any(l.startswith("CONFLICT dropped DEL 99") and "invalid position" in l for l in a.cmd(f"@{cur} DEL 99")))
# window: 1030 more changes make rev `cur` too old
for i in range(1030): a.send("UPD 0 w%d" % i)
a.cmd("GET")
r=a.cmd(f"@{cur} UPD 0 old"); check("revision outside window refused", any("too old" in l and "send GET to resync" in l for l in r), r)
a.close(); b.close()

# ---- edits within a line (CINS / CDEL) ----
c1=Conn("carol"); c2=Conn("dave")
c1.cmd("NEW chars"); c2.cmd("OPEN chars")
c1.cmd("INS 0 hello world")                                   # rev 1
r=c2.cmd("@1 CINS 0 5 ,")                                     # rev 2: "hello, world"
check("CINS acknowledged with line and column", "ACK 2 CINS 0 5" in r, r)
r=c1.cmd("@1 CINS 0 11 !")                                    # rev 3: end of line as of rev 1
check("typing at the end of a line someone changed lands at the new end",
      "ACK 3 CINS 0 12" in r and c1.get()[1]==["hello, world!"], (r, c1.get()))
# dave's APPLY travels on his own connection: it may arrive after carol's ACK.
try: c2.wait_for(lambda l: l=="APPLY 3 carol CINS 0 12 !", timeout=10); got=True
except TimeoutError: got=False
check("others get APPLY with line, column and text", got, c2.lines[-3:])
c2.cmd("@3 CDEL 0 5")                                         # rev 4: delete the comma
r=c1.cmd("@3 CDEL 0 5")
check("deleting a character someone already deleted is dropped",
      any(l.startswith("CONFLICT dropped CDEL 0 5 @3: that character was already deleted by dave at rev 4") for l in r), r)
r=c1.cmd("@3 CINS 0 7 big ")                                  # after "hello, " as of rev 3
check("typing after a deleted character still lands in the right place",
      "ACK 5 CINS 0 6" in r and c1.get()[1]==["hello big world!"], (r, c1.get()))
c2.cmd("UPD 0 new line")                                      # rev 6
r=c1.cmd("@5 CINS 0 0 x")
check("typing on a line someone replaced is dropped",
      any(l.startswith("CONFLICT dropped CINS 0 0 @5: that line was replaced by dave at rev 6") for l in r), r)
r=c1.cmd("CINS 0 0   ")
check("CINS keeps spaces", c1.get()[1]==["  new line"], c1.get())
check("CINS with no text refused", "ERR usage: CINS <line> <col> <text>" in c1.cmd("CINS 0 1"))
check("CDEL with extra words refused", "ERR usage: CDEL <line> <col>" in c1.cmd("CDEL 0 1 x"))
check("CINS past the end refused", any(l.startswith("ERR invalid position 0 99") for l in c1.cmd("CINS 0 99 x")))
r=c1.cmd(f"@{c1.get()[0]} CDEL 0 99")
check("@rev CDEL past the end dropped", any(l.startswith("CONFLICT dropped CDEL 0 99") and "invalid position" in l for l in r), r)
r=c1.cmd("HISTORY 1")
check("character edits are saved as line updates", any("edit UPD 0   new line (was: new line)" in l for l in r), r)
c1.cmd("UNDO")
check("UNDO of a character edit restores the line", c1.get()[1]==["new line"], c1.get())
c1.cmd("CINS 0 0 zqzqfragment "); c1.cmd("UPD 0 zqzqwhole")
r=c1.cmd("AUTOCOMPLETE zqzq")
check("words are learned from whole lines, not from typing in progress",
      any("zqzqwhole" in l and "zqzqfragment" not in l for l in r if l.startswith("SUGGEST")), r)
c1.close(); c2.close()

# ---- splitting and joining lines (SPLIT / JOIN) ----
e=Conn("erin"); f=Conn("fay")
e.cmd("NEW breaks"); f.cmd("OPEN breaks")
e.cmd("INS 0 hello world")                                    # rev 1
r=f.cmd("@1 SPLIT 0 5")                                       # rev 2: "hello" / " world"
check("SPLIT acknowledged with line and column", "ACK 2 SPLIT 0 5" in r, r)
r=e.cmd("@1 CINS 0 11 !")                                     # rev 3: end of the line as of rev 1
check("typing after the split point follows the text to the new line",
      "ACK 3 CINS 1 6" in r and e.get()[1]==["hello", " world!"], (r, e.get()))
check("others get APPLY ... SPLIT <line> <col>", any(l=="APPLY 2 fay SPLIT 0 5" for l in e.lines), e.lines[-6:])
r=e.cmd("@3 JOIN 0")                                          # rev 4
check("JOIN acknowledged with the column where the lines meet", "ACK 4 JOIN 0 5" in r, r)
r=f.cmd("@3 CINS 1 0 X")                                      # rev 5: start of the second line, as of rev 3
check("typing on a joined line lands after the first line's text",
      "ACK 5 CINS 0 5" in r and f.get()[1]==["helloX world!"], (r, f.get()))
check("others get APPLY ... JOIN <line> <col>", "APPLY 4 erin JOIN 0 5" in f.lines, f.lines[-8:])
r=f.cmd("@3 JOIN 0")
check("joining lines someone already joined is dropped",
      any(l.startswith("CONFLICT dropped JOIN 0 @3: those lines were joined by erin at rev 4") for l in r), r)
e.cmd("SPLIT 0 5")                                            # rev 6: "hello" / "X world!"
r=f.cmd("@5 DEL 0")
check("deleting a line someone split is dropped",
      any(l.startswith("CONFLICT dropped DEL 0 @5: that line was split by erin at rev 6") for l in r), r)
r=e.cmd("@6 UPD 1 replaced"); e.cmd("UNDO")                   # rev 7, undone at rev 8
r=f.cmd("@6 JOIN 0")
check("joining a line someone replaced is dropped",
      any(l.startswith("CONFLICT dropped JOIN 0 @6: that line was replaced by erin at rev 7") for l in r), r)
f.cmd("@8 SPLIT 1 1")                                         # rev 9: "hello" / "X" / " world!"
r=e.cmd("@8 SPLIT 1 1")                                       # rev 10: same place
check("two Enters at the same place make an empty line between",
      "ACK 10 SPLIT 2 0" in r and e.get()[1]==["hello", "X", "", " world!"], (r, e.get()))
check("SPLIT needs a column", "ERR usage: SPLIT <line> <col>" in e.cmd("SPLIT 0"))
check("JOIN takes no text", "ERR usage: JOIN <line>" in e.cmd("JOIN 0 x"))
check("JOIN of the last line refused", any(l.startswith("ERR invalid position 3") for l in e.cmd("JOIN 3")))
check("SPLIT past the end refused", any(l.startswith("ERR invalid position 0 99") for l in e.cmd("SPLIT 0 99")))
r=e.cmd("HISTORY 1")
check("HISTORY shows the split", any("edit SPLIT 2 at 0 (was:  world!)" in l for l in r), r)
with e.cv: e.pos=len(e.lines)
e.cmd("UNDO")
check("UNDO of a split joins the lines again",
      any(l=="APPLY 11 erin JOIN 2 0" for l in e.lines) and e.get()[1]==["hello", "X", " world!"], (e.lines[-5:], e.get()))
e.cmd("REDO")
check("REDO splits them again", any(l=="APPLY 12 erin SPLIT 2 0" for l in e.lines) and e.get()[1]==["hello", "X", "", " world!"], e.get())
e.cmd("JOIN 0"); e.cmd("UNDO"); e.cmd("REDO")                # revs 13-15
con=sqlite3.connect(DB)
saved=[t for (t,) in con.execute("SELECT text FROM lines l JOIN documents d ON d.id=l.doc_id WHERE d.name='breaks' ORDER BY line_no")]
con.close()
check("split and joined lines are saved", saved==e.get()[1]==["helloX", "", " world!"], (saved, e.get()))
e.close(); f.close()

# ---- end-to-end intent check with concurrent stale edits ----
mon=Conn("monitor"); time.sleep(.2)
mon.cmd("NEW ot"); r=None
start_rev, start_lines = 0, []
for i in range(10): mon.cmd(f"INS {i} init{i}")
start_rev, start_lines = mon.get()
ids=iter(range(1,10**6)); state={start_rev:[(next(ids),t) for t in start_lines]}
actors=[Conn(f"u{k}") for k in range(4)]
for c in actors: c.cmd("OPEN ot")
results=[]; rl=threading.Lock()
def actor(k, c):
    rnd=random.Random(k)
    for j in range(60):
        rev, lines = c.get()
        time.sleep(rnd.random()*0.03)          # others keep editing meanwhile: our view goes stale
        n=len(lines); x=rnd.random()
        if n==0 or x<.4:
            i=rnd.randint(0,n); text=f"i{k}-{j}"; line=f"@{rev} INS {i} {text}"; op=("INS",i,text)
        elif x<.65:
            i=rnd.randrange(n); line=f"@{rev} DEL {i}"; op=("DEL",i,None)
        else:
            i=rnd.randrange(n); text=f"u{k}-{j}"; line=f"@{rev} UPD {i} {text}"; op=("UPD",i,text)
        with c.cv: c.pos=len(c.lines)
        c.send(line)
        reply,_=c.wait_for(lambda l: l.startswith(f"CONFLICT dropped") or l.startswith("ACK "))
        with rl: results.append((k, rev, op, reply))
ts=[threading.Thread(target=actor,args=(k,c)) for k,c in enumerate(actors)]
[t.start() for t in ts]; [t.join() for t in ts]
mon.get()   # its reply comes after every APPLY sent to the monitor before it

# rebuild every revision from the monitor's APPLY stream, giving each line an identity
applies=[l for l in mon.lines if l.startswith("APPLY ")]
applies=[l for l in applies if int(l.split()[1])>start_rev]
consecutive=[int(l.split()[1]) for l in applies]==list(range(start_rev+1,start_rev+1+len(applies)))
check("APPLY revisions arrive in order with no gaps", consecutive)
for l in applies:
    p=l.split(" ",5); rev=int(p[1]); op=p[3]; pos=int(p[4]); text=p[5] if len(p)>5 else None
    s=list(state[rev-1])
    if op=="INS": s.insert(pos,(next(ids),text))
    elif op=="DEL": del s[pos]
    else: s[pos]=(s[pos][0],text)
    state[rev]=s
final_rev=max(state)
bad=[]; drops=0; shifted=0
for k, base, (op,i,text), reply in results:
    base_state=state[base]
    if reply.startswith("CONFLICT dropped"):
        drops+=1
        at=int(reply.rsplit("rev ",1)[1]); target=base_state[i][0]
        if op=="INS" or not (target in [x[0] for x in state[at-1]] and target not in [x[0] for x in state[at]]):
            bad.append(("bad drop",k,base,op,i,reply))
        continue
    p=reply.split(" "); rev=int(p[1]); pos=int(p[3])   # ACK <rev> <op> <pos>
    if pos!=i: shifted+=1
    before=state[rev-1]
    if op in ("DEL","UPD"):
        if before[pos][0]!=base_state[i][0]: bad.append(("wrong line",k,base,op,i,reply))
    else:
        after=[x[0] for x in state[rev]]; me=after[pos]
        above={x[0] for x in base_state[:i]}; below={x[0] for x in base_state[i:]}
        for idx,x in enumerate(after):
            if (x in above and idx>pos) or (x in below and idx<pos): bad.append(("insert order",k,base,i,reply)); break
check(f"{len(results)} stale edits from 4 users: every one hit its intended line ({shifted} adjusted, {drops} dropped)", not bad and len(results)==240 and shifted>20, bad[:3])
rev_now, text_now = mon.get()
check("monitor's rebuilt text == server text", rev_now==final_rev and [t for _,t in state[final_rev]]==text_now)
con=sqlite3.connect(DB); rows=[t for (t,) in con.execute("SELECT text FROM lines l JOIN documents d ON d.id=l.doc_id WHERE d.name='ot' ORDER BY line_no")]; con.close()
check("database == server text", rows==text_now)
for c in actors+[mon]: c.close()
stop()

# after a restart, revisions from before it can't be adjusted
start(); c=Conn("zed"); c.cmd("OPEN ot"); rev,_=c.get()
r=c.cmd(f"@{rev-1} INS 0 x"); check("pre-restart revision refused after restart", any("too old" in l for l in r), r)
r=c.cmd(f"@{rev} INS 0 x"); check("current revision accepted after restart", any(l == f"ACK {rev+1} INS 0" for l in r), r)
c.close(); stop()
all_logs="".join(logs)
check("no sanitizer or storage errors", "Sanitizer" not in all_logs and "[STORAGE] " not in all_logs, all_logs[all_logs.find("WARNING"):][:1500])
finish()

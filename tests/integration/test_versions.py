"""Versions: SNAP, VERSIONS, DIFF, RESTORE, replicas staying in step, upgrade of an old database."""
from common import *

import re as _re
def _norm(out):
    out=_re.sub(r"APPLY \d+ ", "APPLY ", out)
    out=_re.sub(r"^DOC (\d+) rev \d+$", r"DOC \1", out, flags=_re.M)
    return out
import socket, subprocess, time, sys, signal, sqlite3, os, threading, random, shutil
DB=SP+"/v.db"
def rmdb(p):
    for f in (p, p+"-wal", p+"-shm"):
        if os.path.exists(f): os.remove(f)
rmdb(DB); shutil.copy("SourceCode/words.txt", SP+"/dict.txt")
srv=None; logs=[]
import atexit
srv=None
atexit.register(lambda: srv and srv.poll() is None and srv.kill())   # if a check raises
def start(db=DB):
    global srv
    srv=subprocess.Popen([SERVER,"-P","-d",db,"-w",SP+"/dict.txt"],stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True)
    for _ in range(100):
        try: socket.create_connection(("127.0.0.1",12345)).close(); time.sleep(.2); return
        except OSError: time.sleep(.1)
def stop():
    srv.send_signal(signal.SIGINT); out,_=srv.communicate(timeout=10); logs.append(out); return out
def conn(name=None):
    s=socket.create_connection(("127.0.0.1",12345)); s.settimeout(.3)
    if name: s.sendall(f"LOGIN {name}\n".encode())
    drain(s); return s
def drain(s):
    out=b""
    try:
        while True:
            d=s.recv(1<<16)
            if not d: break
            out+=d
    except socket.timeout: pass
    return _norm(out.decode())
MARK="ERR usage: CURSOR <line>\n"
def quick_drain(s):
    s.settimeout(.05); r=drain(s); s.settimeout(.5); return r
def cmd(s, line):
    """Send a command, then a marker command; replies come back in order, so
    everything before the marker's reply is this command's answer."""
    quick_drain(s); s.sendall((line+"\nCURSOR x\n").encode())
    buf=""; s.settimeout(10)
    while MARK not in buf: buf+=s.recv(1<<16).decode()
    s.settimeout(.5)
    return _norm(buf[:buf.index(MARK)])
def get(s):
    r=cmd(s,"GET"); return r[r.index("DOC "):]
def db_text(doc, db=DB):
    c=sqlite3.connect(db); rows=c.execute("SELECT text FROM lines l JOIN documents d ON d.id=l.doc_id WHERE d.name=? ORDER BY line_no",(doc,)).fetchall(); c.close()
    return f"DOC {len(rows)}\n"+"".join(t+"\n" for (t,) in rows)

class Replica:
    """A client that keeps its own copy of the document purely from server messages."""
    def __init__(self):
        self.s=socket.create_connection(("127.0.0.1",12345)); self.s.settimeout(.5)
        self.buf=""; self.lines=[]; self.pending_doc=None; self.msgs=[]
    def pump(self, wait=.5):
        end=time.time()+wait
        while True:
            try:
                d=self.s.recv(1<<16)
                if not d: break
                self.buf+=d.decode(); end=time.time()+wait
            except socket.timeout:
                if time.time()>=end: break
        while "\n" in self.buf:
            line,self.buf=self.buf.split("\n",1); self.msgs.append(line)
            if self.pending_doc is not None:
                self.pending_doc[1].append(line)
                if len(self.pending_doc[1])==self.pending_doc[0]:
                    self.lines=self.pending_doc[1]; self.pending_doc=None
                continue
            p=line.split(" ")
            if p[0]=="DOC":
                n=int(p[1]); self.pending_doc=(n,[])
                if n==0: self.lines=[]; self.pending_doc=None
            elif p[0]=="APPLY":
                op,pos=p[3],int(p[4]); text=line.split(" ",5)[5] if len(p)>5 else ""
                if op=="INS": self.lines.insert(pos,text)
                elif op=="DEL": del self.lines[pos]
                elif op=="UPD": self.lines[pos]=text
    def text(self): return f"DOC {len(self.lines)}\n"+"".join(l+"\n" for l in self.lines)


start()
a=conn("alice"); b=conn("bob")
for l in ["INS 0 one","INS 1 two","INS 2 three"]: a.sendall((l+"\n").encode())
time.sleep(.3); drain(a); drain(b)
r=cmd(a,"SNAP"); check("SNAP broadcasts", r=="SNAPSHOT alice v1\n", r)
check("room sees SNAPSHOT", drain(b)=="SNAPSHOT alice v1\n")
cmd(b,"UPD 1 TWO"); cmd(b,"INS 3 four"); drain(a)
r=cmd(b,"SNAP added four"); check("SNAP with label", r=="SNAPSHOT bob v2 added four\n", r); drain(a)
check("label too long refused", cmd(a,"SNAP "+"x"*101).startswith("ERR label too long"))
r=cmd(a,"VERSIONS"); L=r.splitlines()
check("VERSIONS chain", L[0]=="VERSIONS 2" and L[1].startswith("v1 by alice at ") and "(rev 3, 3 lines)" in L[1]
      and L[2].startswith('  v2 "added four" by bob at ') and L[2].endswith("(rev 5, 4 lines)  <- current"), L)

r=cmd(a,"DIFF v1 v2"); check("DIFF two versions", r=="DIFF v1 v2 +2 -1\n- 1 two\n+ 1 TWO\n+ 3 four\n", r)
cmd(a,"DEL 0")
r=cmd(a,"DIFF 2"); check("DIFF version vs current (accepts 2 or v2)", r=="DIFF v2 current +0 -1\n- 0 one\n", r)
r=cmd(a,"DIFF v1 v1"); check("DIFF identical", r=="DIFF v1 v1 +0 -0\n", r)
for bad in ("DIFF","DIFF x","DIFF v0","DIFF 1 2 3","RESTORE","RESTORE v1 extra"):
    if not cmd(a,bad).startswith("ERR usage"): check("usage error for "+bad, False)
check("missing version", cmd(a,"DIFF v9").startswith("ERR no such version v9") and cmd(a,"RESTORE 9").startswith("ERR no such version v9"))
drain(b)

# RESTORE: a replica in the room must end up with exactly the restored text
rep=Replica(); rep.pump(); rep.s.sendall(b"LOGIN watcher\n"); rep.pump()
check("replica starts in sync", rep.text()==get(a), (rep.text(), get(a)))
before=get(a)
r=cmd(a,"RESTORE v1")
check("RESTORE reports saved version", r.rstrip().endswith("RESTORED alice v1 rev %s (previous text saved as v3)" % r.rstrip().split(" rev ")[1].split(" ")[0]) and "APPLY alice" in r, r)
rep.pump()
v1="DOC 3\none\ntwo\nthree\n"
check("text equals v1", get(a)==v1, get(a))
check("replica rebuilt v1 from APPLY messages", rep.text()==v1, rep.text())
check("DB equals v1", db_text("default")==v1)
check("undo cleared by restore", cmd(a,"UNDO").startswith("ERR nothing to undo"))
r=cmd(a,"VERSIONS"); L=r.splitlines()
check("auto-saved version is child of v2, v1 current", L[0]=="VERSIONS 3" and L[1].endswith("<- current") and L[1].startswith("v1 ")
      and L[3].startswith('    v3 "auto: before restoring v1" by alice'), L)
r=cmd(a,"HISTORY 3"); check("HISTORY shows restore edits", r.count(" alice restore ")==3, r)
r=cmd(a,"RESTORE v1"); check("RESTORE when already matching", "(text already matched)" in r and "APPLY" not in r, r)
check("no extra version when matching", cmd(a,"VERSIONS").startswith("VERSIONS 3\n"))

# branch: edit after restoring v1 and save -> v4 is a child of v1
cmd(a,"INS 3 branch line"); cmd(a,"SNAP branch")
r=cmd(a,"VERSIONS"); L=r.splitlines()
check("new SNAP branches from restored version", L==[L[0]]+[L[1],L[2],L[3],L[4]] and L[0]=="VERSIONS 4"
      and L[1].startswith("v1 ") and L[2].startswith("  v2 ") and L[3].startswith("    v3 ") and L[4].startswith('  v4 "branch"') and L[4].endswith("<- current"), L)
cmd(a,"RESTORE v3"); rep.pump()
check("restore the auto-saved text", get(a)==before and rep.text()==before, (get(a), before))
drain(b)

# randomized: many edits/snapshots/restores; replica, memory and DB always agree
# Each step sends its command and VERSIONS together and waits for both replies:
# sending the command alone left its reply to turn up in front of the next one's
# on a slow machine.
def versions_count(r): return int(_re.search(r"^VERSIONS (\d+)$", r, _re.M).group(1))
random.seed(3); nvers=versions_count(cmd(a,"VERSIONS"))
for i in range(300):
    n=int(get(a).split()[1]); x=random.random()
    if x<.45: op=f"INS {random.randint(0,n)} r{random.randint(0,9)}"
    elif x<.6 and n: op=f"DEL {random.randint(0,n-1)}"
    elif x<.7 and n: op=f"UPD {random.randint(0,n-1)} u{random.randint(0,9)}"
    elif x<.8: op="SNAP"
    else: op=f"RESTORE v{random.randint(1,nvers)}"
    nvers=versions_count(cmd(a, op+"\nVERSIONS"))
rep.pump(1)
mem=get(a)
check("300 random ops incl. restores: replica == memory == DB", rep.text()==mem==db_text("default"), (rep.text()[:150], mem[:150], db_text("default")[:150]))

# concurrent: two editors while a third keeps restoring; replica must stay exact
c=conn("carol")
def editor(s,tag):
    for j in range(60):
        s.sendall(f"INS 0 {tag}{j}\n".encode()); time.sleep(.005)
def restorer(s):
    for j in range(15):
        s.sendall(f"RESTORE v{random.randint(1,nvers)}\n".encode()); time.sleep(.02)
ts=[threading.Thread(target=editor,args=(a,"a")),threading.Thread(target=editor,args=(b,"b")),threading.Thread(target=restorer,args=(c,))]
[t.start() for t in ts]; [t.join() for t in ts]; time.sleep(1); rep.pump(1.5)
mem=get(a)
check("concurrent edits + restores: replica == memory == DB", rep.text()==mem==db_text("default"), (rep.text()[:150], mem[:150]))
vers_before=cmd(a,"VERSIONS"); hist_before=cmd(a,"HISTORY 5")
for s in (a,b,c,rep.s): s.close()
stop()

start(); a=conn("alice")
check("versions survive restart", cmd(a,"VERSIONS")==vers_before)
check("history survives restart", cmd(a,"HISTORY 5")==hist_before)
r=cmd(a,"DIFF v1 v2"); check("DIFF after restart", r=="DIFF v1 v2 +2 -1\n- 1 two\n+ 1 TWO\n+ 3 four\n", r)
a.close(); stop()

# upgrade from a v2 database (previous release) with existing history
OLD=SP+"/v2.db"; rmdb(OLD)
con=sqlite3.connect(OLD); con.executescript("""
CREATE TABLE documents (id INTEGER PRIMARY KEY, name TEXT UNIQUE NOT NULL, created_at INTEGER NOT NULL DEFAULT (strftime('%s','now')), head_rev INTEGER NOT NULL DEFAULT 0);
CREATE TABLE lines (doc_id INTEGER NOT NULL REFERENCES documents(id) ON DELETE CASCADE, line_no INTEGER NOT NULL, text TEXT NOT NULL, author TEXT, updated_at INTEGER, PRIMARY KEY (doc_id, line_no));
CREATE TABLE operations (doc_id INTEGER NOT NULL REFERENCES documents(id) ON DELETE CASCADE, rev INTEGER NOT NULL, user TEXT, source TEXT NOT NULL CHECK (source IN ('edit','undo','redo')), type TEXT NOT NULL CHECK (type IN ('INS','DEL','UPD')), position INTEGER NOT NULL, old_text TEXT, new_text TEXT, ts INTEGER NOT NULL DEFAULT (strftime('%s','now')), PRIMARY KEY (doc_id, rev));
INSERT INTO documents(id,name,head_rev) VALUES (1,'default',2);
INSERT INTO lines VALUES (1,0,'kept 0','dave',0),(1,1,'kept 1','dave',0);
INSERT INTO operations(doc_id,rev,user,source,type,position,new_text) VALUES (1,1,'dave','edit','INS',0,'kept 0'),(1,2,'dave','edit','INS',1,'kept 1');
PRAGMA user_version=2;"""); con.commit(); con.close()
start(OLD); a=conn("erin")
check("v2 db: text intact", get(a)=="DOC 2\nkept 0\nkept 1\n")
r=cmd(a,"HISTORY"); check("v2 db: old history kept", r.startswith("HISTORY 2\n") and " dave edit INS 1 kept 1" in r, r)
cmd(a,"SNAP"); cmd(a,"UPD 0 changed"); r=cmd(a,"RESTORE v1")
check("v2 db: restore works (new 'restore' source allowed)", "RESTORED erin v1" in r and get(a)=="DOC 2\nkept 0\nkept 1\n", r)
cmd(a,"SPLIT 0 2"); r=cmd(a,"HISTORY 1")
check("v2 db: SPLIT works and is logged", get(a)=="DOC 3\nke\npt 0\nkept 1\n" and " erin edit SPLIT 0 at 2 (was: kept 0)" in r, (get(a), r))
a.close(); out=stop()
check("v2 db: migration logged", "Upgraded database schema from v2 to v8" in out, out)
con=sqlite3.connect(OLD); v=con.execute("PRAGMA user_version").fetchone()[0]
chk=con.execute("SELECT sql FROM sqlite_master WHERE name='operations'").fetchone()[0]; con.close()
check("v2 db: now schema v8 with new CHECKs", v==8 and "'restore'" in chk and "'SPLIT','JOIN'" in chk and "session" in chk, (v,chk))

# upgrade from v4 (the same tables without operations.session)
con=sqlite3.connect(OLD); con.executescript("DROP INDEX operations_session; ALTER TABLE operations DROP COLUMN session; ALTER TABLE documents DROP COLUMN owner; ALTER TABLE documents DROP COLUMN everyone; PRAGMA user_version=4;")
before=con.execute("SELECT * FROM operations ORDER BY doc_id, rev").fetchall(); con.close()
start(OLD); a=conn("erin"); r=cmd(a,"SESSION s1")+cmd(a,"@%d INS 0 new" % before[-1][1]); r2=cmd(a,"RESUME"); a.close(); out=stop()
con=sqlite3.connect(OLD); rows=con.execute("SELECT * FROM operations ORDER BY doc_id, rev").fetchall(); con.close()
check("v4 db: upgraded, history kept, sessions recorded", "Upgraded database schema from v4 to v8" in out and
      [x[:-1] for x in rows[:-1]]==before and rows[-1][-1]=="s1" and r2.startswith("RESUME %d\n" % rows[-1][1]), (out[-300:],r,r2,rows[-2:]))

all_logs="".join(logs)
check("no sanitizer or storage errors", "Sanitizer" not in all_logs and "[STORAGE] " not in all_logs.replace("[STORAGE] Upgraded",""), all_logs[all_logs.find("WARNING"):][:1500] or all_logs[:800])
finish()

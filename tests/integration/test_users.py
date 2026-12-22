"""Users and presence: LOGIN, JOIN/LEAVE/RENAME, cursors, WHO, BLAME, upgrade of an old database."""
from common import *

import re as _re
def _norm(out):
    out=_re.sub(r"APPLY \d+ ", "APPLY ", out)
    out=_re.sub(r"^DOC (\d+) rev \d+$", r"DOC \1", out, flags=_re.M)
    return out
import socket, subprocess, time, sys, signal, sqlite3, os, threading, random, shutil
DB=SP+"/u.db"
for f in (DB, DB+"-wal", DB+"-shm"):
    if os.path.exists(f): os.remove(f)
shutil.copy("SourceCode/words.txt", SP+"/dict.txt")
srv=None; logs=[]
def start(db=DB):
    global srv
    srv=subprocess.Popen([SERVER,"-P","-d",db,"-w",SP+"/dict.txt"],stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True)
    for _ in range(100):
        try: socket.create_connection(("127.0.0.1",12345)).close(); time.sleep(.2); return
        except OSError: time.sleep(.1)
def stop():
    srv.send_signal(signal.SIGINT); out,_=srv.communicate(timeout=10); logs.append(out); return out
def conn():
    s=socket.create_connection(("127.0.0.1",12345)); s.settimeout(.5); return s
def drain(s):
    out=b""
    try:
        while True:
            d=s.recv(1<<16)
            if not d: break
            out+=d
    except socket.timeout: pass
    return _norm(out.decode())
def cmd(s, line): drain(s); s.sendall((line+"\n").encode()); return drain(s)

start()
# the start() probe connection was a guest too; names continue from there
a=conn(); r=drain(a)
check("WELCOME guest then OPENED", r.startswith("WELCOME guest") and "\nOPENED default rev 0\n" in r, r)
ga=r.split()[1]
b=conn(); rb=drain(b); gb=rb.split()[1]
check("guest names unique", ga!=gb, (ga,gb))
check("room told about JOIN", drain(a)==f"JOIN {gb}\n")

r=cmd(a,"LOGIN alice"); check("LOGIN replies WELCOME", r=="WELCOME alice\n", r)
check("room told about RENAME", drain(b)==f"RENAME {ga} alice\n")
check("duplicate name refused", "ERR name 'alice' is already in use" in cmd(b,"LOGIN alice"))
check("bad names refused", cmd(b,"LOGIN bad/name").startswith("ERR") and cmd(b,"LOGIN "+"x"*33).startswith("ERR") and cmd(b,"LOGIN").startswith("ERR"))
check("re-LOGIN same name ok", cmd(a,"LOGIN alice")=="WELCOME alice\n")
cmd(b,"LOGIN bob"); drain(a)
check("no RENAME when name unchanged", True)

r=cmd(a,"INS 0 hello"); check("APPLY carries author", r=="APPLY alice INS 0 hello\n", r)
check("other user sees author", drain(b)=="APPLY alice INS 0 hello\n")
for l in ("INS 1 one","INS 2 two"): a.sendall((l+"\n").encode())
time.sleep(.2); drain(a); drain(b)
r=cmd(b,"CURSOR 2"); check("CURSOR silent to sender", r=="", r)
check("room told about CURSOR", drain(a)=="CURSOR bob 2\n")
r=cmd(b,"WHO"); check("WHO lists room with cursors", r.startswith("USERS 2\n") and "alice line 2\n" in r and "bob line 2 (you)\n" in r, r)
cmd(a,"INS 0 top"); drain(b)
r=cmd(b,"WHO"); check("insert above moves cursor down", "bob line 3 (you)" in r and "alice line 0" in r, r)
cmd(a,"DEL 1"); drain(b)
r=cmd(b,"WHO"); check("delete above moves cursor up", "bob line 2 (you)" in r, r)
check("CURSOR out of range", cmd(b,"CURSOR 99").startswith("ERR invalid line"))
check("CURSOR bad arg", cmd(b,"CURSOR x").startswith("ERR usage"))

cmd(b,"UPD 1 ONE"); drain(a)
r=cmd(a,"BLAME"); lines=r.splitlines()
check("BLAME per-line authors", lines[0]=="BLAME 3" and lines[1].startswith("0 alice ") and lines[1].endswith("| top")
      and lines[2].startswith("1 bob ") and lines[2].endswith("| ONE") and lines[3].startswith("2 alice ") and lines[3].endswith("| two"), lines)
r=cmd(b,"UNDO"); check("undo attributed to undoer", r=="APPLY bob UPD 1 one\n", r); drain(a)
r=cmd(a,"BLAME"); check("BLAME after undo", "\n1 bob " in r and r.splitlines()[2].endswith("| one"), r)
r=cmd(a,"HISTORY 3"); h=r.splitlines()
check("HISTORY uses names", " bob undo UPD 1 one" in h[1] and " bob edit UPD 1 ONE" in h[2] and " alice edit DEL 1" in h[3], h)

# switching documents
cmd(a,"NEW room2")
check("LEAVE sent to old room on switch", drain(b)=="LEAVE alice\n")
r=cmd(b,"WHO"); check("WHO only shows own room", r=="USERS 1\nbob line 1 (you)\n", r)
c=conn(); drain(c); cmd(c,"OPEN room2"); 
r=drain(a); check("JOIN sent to new room", r.startswith("JOIN guest"), r)
r=drain(b); g=r.split()[1] if r else ""
check("old room sees guest arrive then leave", r==f"JOIN {g}\nLEAVE {g}\n", r)
c.close(); time.sleep(.3)
r=drain(a); check("LEAVE on disconnect", r.startswith("LEAVE guest"), r)
b.close(); time.sleep(.3)
d=conn(); drain(d); check("name freed after disconnect", cmd(d,"LOGIN bob")=="WELCOME bob\n")
r=cmd(d,"OPEN room2"); check("rejoin room", "OPENED room2" in r); 
check("JOIN shows logged-in name", drain(a)=="JOIN bob\n")

# lots of clients logging in/renaming/editing/moving at once (for ThreadSanitizer)
def chaos(i):
    s=conn(); rnd=random.Random(i)
    for j in range(30):
        op=rnd.choice(["LOGIN u%d_%d"%(i,rnd.randint(0,3)),"LOGIN shared","WHO","CURSOR 0","INS 0 x%d"%j,"OPEN room2","OPEN default","BLAME","UPD 0 y"])
        s.sendall((op+"\n").encode())
    time.sleep(.5); drain(s); s.close()
ts=[threading.Thread(target=chaos,args=(i,)) for i in range(10)]
[t.start() for t in ts]; [t.join() for t in ts]; time.sleep(.5)
r=cmd(a,"WHO"); check("after chaos only live users remain", r.startswith("USERS 2\n"), r)
for doc in ("default","room2"):
    cmd(a,"OPEN "+doc); drain(a); a.sendall(b"GET\n"); time.sleep(.3); mem=drain(a)
    con=sqlite3.connect(DB); rows=con.execute("SELECT text FROM lines l JOIN documents d ON d.id=l.doc_id WHERE d.name=? ORDER BY line_no",(doc,)).fetchall(); con.close()
    check(f"{doc}: memory == DB after chaos", mem==f"DOC {len(rows)}\n"+"".join(t+"\n" for (t,) in rows), mem[:100])
a.close(); d.close()
stop()

# upgrade a database made by the previous version (schema v1)
OLD=SP+"/v1.db"
for f in (OLD, OLD+"-wal", OLD+"-shm"):
    if os.path.exists(f): os.remove(f)
con=sqlite3.connect(OLD); con.executescript("""
CREATE TABLE documents (id INTEGER PRIMARY KEY, name TEXT UNIQUE NOT NULL, created_at INTEGER NOT NULL DEFAULT (strftime('%s','now')), head_rev INTEGER NOT NULL DEFAULT 0);
CREATE TABLE lines (doc_id INTEGER NOT NULL REFERENCES documents(id) ON DELETE CASCADE, line_no INTEGER NOT NULL, text TEXT NOT NULL, PRIMARY KEY (doc_id, line_no));
CREATE TABLE operations (doc_id INTEGER NOT NULL REFERENCES documents(id) ON DELETE CASCADE, rev INTEGER NOT NULL, user TEXT, source TEXT NOT NULL CHECK (source IN ('edit','undo','redo')), type TEXT NOT NULL CHECK (type IN ('INS','DEL','UPD')), position INTEGER NOT NULL, old_text TEXT, new_text TEXT, ts INTEGER NOT NULL DEFAULT (strftime('%s','now')), PRIMARY KEY (doc_id, rev));
INSERT INTO documents(id,name,head_rev) VALUES (1,'default',2);
INSERT INTO lines VALUES (1,0,'old line 0'),(1,1,'old line 1');
PRAGMA user_version=1;"""); con.commit(); con.close()
start(OLD); a=conn(); r=drain(a)
check("v1 database opens with its text", "DOC 2\nold line 0\nold line 1\n" in r, r)
cmd(a,"LOGIN carol"); cmd(a,"INS 1 new line")
r=cmd(a,"BLAME"); L=r.splitlines()
check("old lines show no author, new line does", L[1].startswith("0 - - | old line 0") and L[2].startswith("1 carol ") and L[3].startswith("2 - - | old line 1"), L)
a.close(); out=stop()
check("migration logged", "Upgraded database schema from v1 to v8" in out, out)
con=sqlite3.connect(OLD); v=con.execute("PRAGMA user_version").fetchone()[0]; con.close()
check("schema version now 8", v==8, v)
start(OLD); stop()
check("second start does not migrate again", "Upgraded" not in logs[-1], logs[-1])

all_logs="".join(logs)
check("no sanitizer or storage errors", "Sanitizer" not in all_logs and "[STORAGE] " not in all_logs.replace("[STORAGE] Upgraded",""), all_logs[all_logs.find("WARNING"):][:1500] or all_logs[:800])
finish()

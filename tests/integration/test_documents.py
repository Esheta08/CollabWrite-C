"""Documents and SQLite storage: NEW/OPEN/LIST, persistence across restarts, rooms, concurrent edits."""
from common import *

import re as _re
def _norm(out):
    out=_re.sub(r"APPLY \d+ ", "APPLY ", out)
    out=_re.sub(r"^DOC (\d+) rev \d+$", r"DOC \1", out, flags=_re.M)
    return out
import socket, subprocess, time, sys, threading, signal, random, sqlite3, os
DB=SP+"/t.db"
for f in (DB, DB+"-wal", DB+"-shm"):
    if os.path.exists(f): os.remove(f)
import shutil; shutil.copy("SourceCode/words.txt", SP+"/dict.txt")
srv=None; logs=[]
def start():
    global srv
    srv=subprocess.Popen([SERVER,"-P","-d",DB,"-w",SP+"/dict.txt"],stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True)
    for _ in range(100):
        try: socket.create_connection(("127.0.0.1",12345)).close(); return
        except OSError: time.sleep(.1)
def stop():
    srv.send_signal(signal.SIGINT); out,_=srv.communicate(timeout=10); logs.append(out); return out
def conn():
    s=socket.create_connection(("127.0.0.1",12345)); s.settimeout(.6); return s
def drain(s):
    out=b""
    try:
        while True:
            d=s.recv(1<<16)
            if not d: break
            out+=d
    except socket.timeout: pass
    import re
    out=_norm(out.decode())
    out=re.sub(r"APPLY \S+ ", "APPLY ", out)
    out=re.sub(r"^(WELCOME|JOIN|LEAVE) \S+\n", "", out, flags=re.M)
    return out
def get(s):
    drain(s); s.sendall(b"GET\n"); time.sleep(.3); r=drain(s); return r[r.index("DOC "):]
def db_text(doc):
    c=sqlite3.connect(DB)
    rows=c.execute("SELECT l.line_no,l.text FROM lines l JOIN documents d ON d.id=l.doc_id WHERE d.name=? ORDER BY line_no",(doc,)).fetchall()
    c.close()
    nums=[r[0] for r in rows]
    return nums==list(range(len(rows))), f"DOC {len(rows)}\n"+"".join(r[1]+"\n" for r in rows)

start()
startup_conn_test=conn(); startup_conn_test.close()
a=conn(); b=conn()
r=drain(a); check("joins default on connect", r.startswith("OPENED default rev 0\nDOC 0\n"), r); drain(b)

# --- regression: undo/redo still correct ---
a.sendall(b"INS 0 A\nINS 1 B\nINS 2 C\n"); time.sleep(.2); drain(a); drain(b)
a.sendall(b"UNDO\nUNDO\nGET\n"); r=drain(a)
check("undo twice", r.endswith("DOC 1\nA\n") and "APPLY DEL 2" in r, r)
a.sendall(b"REDO\nREDO\nREDO\n"); r=drain(a)
check("redo + nothing to redo", "APPLY INS 2 C" in r and "ERR nothing to redo" in r, r)
a.sendall(b"UPD 1 X\nDEL 0\nUNDO\n"); drain(a)
check("default doc in DB matches memory", db_text("default")[1]==get(a), (db_text("default"), get(a)))
drain(b)

# --- documents ---
a.sendall(b"NEW notes\n"); r=drain(a)
check("NEW creates and opens", r.startswith("OPENED notes rev 0\nDOC 0\n"), r)
a.sendall(b"INS 0 secret plan\n"); time.sleep(.2); r=drain(a)
check("edit reaches own room", "APPLY INS 0 secret plan" in r, r)
check("other room does not see it", drain(b)=="", "")
a.sendall(b"NEW notes\nOPEN nope\nNEW bad/name\nNEW \nOPEN\n"+b"NEW "+b"x"*65+b"\n"); r=drain(a)
check("NEW/OPEN errors", r.count("ERR")==6 and "already exists" in r and "no such document" in r, r)
b.sendall(b"OPEN notes\n"); r=drain(b)
check("OPEN sends current text", r.startswith("OPENED notes rev 1\nDOC 1\nsecret plan\n"), r)
a.sendall(b"UPD 0 public plan\n"); time.sleep(.2)
check("joined client gets later edits", "APPLY UPD 0 public plan" in drain(b))
a.sendall(b"UNDO\nREDO\nHISTORY 3\n"); time.sleep(.3); r=drain(a)
h=r[r.index("HISTORY"):].splitlines()
check("HISTORY newest first with undo/redo", h[0]=="HISTORY 3" and " redo UPD 0 public plan" in h[1] and " undo UPD 0 secret plan" in h[2] and " edit UPD 0 public plan" in h[3], h)
check("HISTORY records author", " guest" in h[1], h[1])
a.sendall(b"HISTORY x\nHISTORY 0\n"); r=drain(a); check("HISTORY bad args", r.count("ERR")==2, r)
a.sendall(b"LIST\n"); r=drain(a)
check("LIST", r.startswith("DOCS 2\ndefault 3 lines, rev ") and "notes 1 lines, rev 4\n" in r, r)
drain(b)

# --- randomized: DB must equal memory after many edits ---
random.seed(7); a.sendall(b"NEW fuzz\n"); drain(a); n=0
for i in range(400):
    op=random.choice(["INS","INS","DEL","UPD","UNDO","REDO"])
    if op=="INS": cmd=f"INS {random.randint(0,n)} line{i}"
    elif op in("DEL","UPD"):
        if n==0: continue
        cmd=f"{op} {random.randint(0,n-1)}"+(f" upd{i}" if op=="UPD" else "")
    else: cmd=op
    a.sendall((cmd+"\n").encode())
    if i%50==0:
        a.sendall(b"GET\n"); time.sleep(.15); r=drain(a); n=int(r[r.rindex("DOC ")+4:].split()[0])
    else:
        # track n approximately: refresh each step via GET is slow; recompute every step cheaply
        a.sendall(b"GET\n"); r=""
        while "DOC " not in r: r+=a.recv(1<<16).decode()
        while True:
            hdr=r[r.rindex("DOC "):]
            cnt=int(hdr[4:].split()[0]) if "\n" in hdr else None
            if cnt is not None and hdr.count("\n")>=cnt+1: break
            r+=a.recv(1<<16).decode()
        n=cnt
mem=get(a); contig,dbt=db_text("fuzz")
check("400 random edits: DB == memory", dbt==mem and contig, (dbt[:200],mem[:200]))
fuzz_before=mem

# --- concurrency: two rooms written at once ---
cs=[conn() for _ in range(8)]
for i,c in enumerate(cs): drain(c); c.sendall(b"OPEN notes\n" if i%2 else b"OPEN default\n")
time.sleep(.3); [drain(c) for c in cs]
pre_notes=db_text("notes")[1].count("\n")-1; pre_def=db_text("default")[1].count("\n")-1
def w(c,i):
    for j in range(40): c.sendall(f"INS 0 c{i}w{j}\n".encode())
ts=[threading.Thread(target=w,args=(c,i)) for i,c in enumerate(cs)]
[t.start() for t in ts]; [t.join() for t in ts]; time.sleep(1.5)
check("concurrent: notes count", db_text("notes")[1].startswith(f"DOC {pre_notes+160}\n"), db_text("notes")[1][:20])
check("concurrent: default count", db_text("default")[1].startswith(f"DOC {pre_def+160}\n"), db_text("default")[1][:20])
a.sendall(b"OPEN notes\n"); drain(a)
check("concurrent: notes memory == DB", get(a)==db_text("notes")[1])
for c in cs+[a,b]: c.close()
before={d:db_text(d)[1] for d in ("default","notes","fuzz")}
out=stop()
check("clean shutdown", "Shutting down" in out, out[-300:])

# --- restart: everything comes back ---
start(); a=conn(); r=drain(a)
check("default restored on restart", r[r.index("DOC "):]==before["default"], (r[:200],before["default"][:200]))
a.sendall(b"OPEN fuzz\n"); r=drain(a)
check("fuzz restored on restart", r[r.index("DOC "):]==fuzz_before)
a.sendall(b"OPEN notes\nHISTORY 1\n"); r=drain(a)
check("history + rev survive restart", "OPENED notes rev " in r and "HISTORY 1\n#" in r, r[-200:])
a.sendall(b"UNDO\n"); r=drain(a); check("a guest's undo history is not kept over a restart", "ERR nothing to undo" in r, r)
a.close(); stop()
alllogs="".join(logs)
check("no sanitizer reports", "Sanitizer" not in alllogs and "STORAGE]" not in alllogs, alllogs[alllogs.find("WARNING"):][:1500] or alllogs[alllogs.find("STORAGE"):][:500])
finish()

"""doc_sync bots over real connections.

1. Six bots make fast random edits (lines and characters) while another user
   undoes, restores and edits: every copy must equal the server and the database.
2. Four bots type into the same line at the same time: every character each
   of them typed must be there (no lost keystrokes), and all copies agree.
"""
from common import *
import socket, subprocess, time, sys, signal, sqlite3, os, threading, random, shutil
DB=SP+"/e.db"
for f in (DB, DB+"-wal", DB+"-shm"):
    if os.path.exists(f): os.remove(f)
shutil.copy("SourceCode/words.txt", SP+"/dict.txt")
srv=subprocess.Popen([SERVER,"-d",DB,"-w",SP+"/dict.txt"],stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True)
for _ in range(100):
    try: socket.create_connection(("127.0.0.1",12345)).close(); time.sleep(.2); break
    except OSError: time.sleep(.1)
def raw(lines, wait=.5):
    s=socket.create_connection(("127.0.0.1",12345)); s.settimeout(wait)
    for l in lines: s.sendall((l+"\n").encode())
    out=b""
    try:
        while True:
            d=s.recv(1<<16)
            if not d: break
            out+=d
    except socket.timeout: pass
    s.close(); return out.decode()

raw(["NEW fuzz","SNAP empty"])
N=6; OPS=int(sys.argv[2]) if len(sys.argv)>2 else 400
bots=[subprocess.Popen([HELPERS+"/sync_bot",f"b{i}","fuzz",str(OPS),str(i+1)],stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True) for i in range(N)]
# meanwhile someone else keeps doing undo/redo/restore/plain edits in the same document
stop=False
def chaos():
    s=socket.create_connection(("127.0.0.1",12345)); s.settimeout(.05)
    s.sendall(b"LOGIN chaos\nOPEN fuzz\n"); rnd=random.Random(9); k=0
    while not stop:
        c=rnd.choice(["UNDO","REDO","SNAP","RESTORE v1","RESTORE v%d"%rnd.randint(1,5),"INS 0 chaos%d"%k,"DEL 0","UPD 0 chaos%d"%k,
                        "CINS 0 0 Q","CDEL 0 0"])
        s.sendall((c+"\n").encode()); k+=1; time.sleep(.03)
        try:
            while s.recv(1<<16): pass
        except socket.timeout: pass
    s.close()
ct=threading.Thread(target=chaos); ct.start()
for b in bots:
    line=b.stdout.readline()
    if line.strip()!="DONE": check("bot finished", False, (line, b.stderr.read()[:500]))
stop=True; ct.join(); time.sleep(1.5)
outs=[]
for b in bots:
    out,err=b.communicate(input="", timeout=30); outs.append(out)
r=raw(["OPEN fuzz","GET"]); body=r[r.rindex("DOC "):]
hdr=body.split("\n",1)[0]; n=int(hdr.split()[1]); rev=int(hdr.split()[3]); text=body.split("\n")[1:1+n]
stats=[o.split("\n",1)[0] for o in outs]
same=all(o.split("\n",1)[1].split("\n")[:-1]==text and f"REV {rev} LINES {n} " in o.split("\n",1)[0] for o in outs)
check(f"{N} bots x {OPS} fast edits + undo/redo/restore chaos: every copy == server (rev {rev}, {n} lines)", same, stats)
check("no bot had to resync", all(" RESYNCS 0 " in s for s in stats), stats)
con=sqlite3.connect(DB); rows=[t for (t,) in con.execute("SELECT text FROM lines l JOIN documents d ON d.id=l.doc_id WHERE d.name='fuzz' ORDER BY line_no")]; con.close()
check("database == server", rows==text)
check("leading spaces preserved end to end", any("  indented" in t for t in text), text[:5])

# 2. Typing into one line at the same time.
raw(["NEW line","INS 0 |"])
TYPISTS="ABCD"; KEYS=150
bots=[subprocess.Popen([HELPERS+"/sync_bot",f"t{ch}","line",str(KEYS),str(ord(ch)),"type",ch],
                       stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True) for ch in TYPISTS]
for b in bots:
    line=b.stdout.readline()
    if line.strip()!="DONE": check("typist finished", False, (line, b.stderr.read()[:500]))
time.sleep(1)
outs=[b.communicate(input="", timeout=30)[0] for b in bots]
r=raw(["OPEN line","GET"]); body=r[r.rindex("DOC "):].split("\n")
final=body[1]
counts={ch: final.count(ch) for ch in TYPISTS}
check(f"{len(TYPISTS)} people typing {KEYS} keys each into one line: no keystroke lost",
      all(n==KEYS for n in counts.values()) and len(final)==1+KEYS*len(TYPISTS), (counts, len(final)))
check("every typist's copy of the line == server", all(o.split("\n")[1]==final for o in outs), [o.split("\n")[:2] for o in outs])
check("no typist had a change dropped or had to resync",
      all(" RESYNCS 0 DROPPED 0" in o.split("\n")[0] for o in outs), [o.split("\n")[0] for o in outs])
check("indentation kept by server", "  x" in raw(["NEW sp","INS 0   x","GET"]).split("DOC 1 rev 1\n")[1])
srv.send_signal(signal.SIGINT); out,_=srv.communicate(timeout=10)
check("no sanitizer reports", "Sanitizer" not in out, out[out.find("WARNING"):][:1500])
finish()

"""Losing the connection.

1. Protocol: SESSION and RESUME, and edits on an old connection are refused.
2. Four bots write one document through a proxy that keeps cutting their
   connections, also in the middle of messages, while the server is killed and
   restarted: every typed character is there exactly once.
3. The real editor: typing goes on while the server is down, others' changes
   are merged on return, and quitting with unsent changes asks first.
"""
from common import *
import socket, subprocess, time, sys, signal, os, threading, random, shutil, select, pty, fcntl, termios, struct
DB=SP+"/r.db"; DICT=SP+"/dict.txt"
shutil.copy("SourceCode/words.txt", DICT)
LOG=open(SP+"/server.log","w+")
srv=None
def start():
    global srv
    srv=subprocess.Popen([SERVER,"-P","-d",DB,"-w",DICT],stdout=LOG,stderr=subprocess.STDOUT)
    for _ in range(200):
        try: socket.create_connection(("127.0.0.1",12345)).close(); return
        except OSError: time.sleep(.05)
def kill():
    srv.send_signal(signal.SIGKILL); srv.wait()

class C:
    def __init__(self):
        self.s=socket.create_connection(("127.0.0.1",12345)); self.s.settimeout(10); self.buf=b""
    def send(self, *lines): self.s.sendall("".join(l+"\n" for l in lines).encode())
    def line(self):
        while b"\n" not in self.buf:
            d=self.s.recv(1<<16)
            if not d: raise EOFError
            self.buf+=d
        l,self.buf=self.buf.split(b"\n",1); return l.decode()
    def until(self, prefix):
        out=[]
        while True:
            out.append(self.line())
            if out[-1].startswith(prefix): return out
    def get(self, cmd="GET"):
        self.send("CURSOR x"); self.until("ERR usage: CURSOR"); self.send(cmd)
        head=self.until("DOC "); n=int(head[-1].split()[1])
        return head, [self.line() for _ in range(n)]
    def close(self): self.s.close()

start()
# ---- 1. protocol ----
a=C(); a.send("RESUME"); a.until("ERR send SESSION")
check("RESUME needs a session", True)
a.send("SESSION bad id!"); check("bad session id refused", a.until("ERR session ids")[-1].startswith("ERR session ids"))
w=C(); w.send("NEW proto","LOGIN watcher"); w.until("WELCOME watcher")
a.send("SESSION tok1"); a.until("SESSION ok"); a.send("LOGIN ann","OPEN proto"); a.until("OPENED proto"); a.until("DOC ")
check("RESUME before any edit says 0", "RESUME 0" in a.get("RESUME")[0])
a.send("@0 INS 0 one"); a.until("ACK 1")
w.send("INS 1 two"); w.until("APPLY 2 ")
head,text=a.get("RESUME")
check("RESUME gives this session's last edit and the document", "RESUME 1" in head and head[-1]=="DOC 2 rev 2" and text==["one","two"], (head,text))
b=C(); b.send("SESSION tok1"); b.until("SESSION ok")
try: a.send("@2 INS 0 late")                       # the old connection speaks up after being replaced
except OSError: pass
try:
    while True: a.line()
except (EOFError, OSError): closed=True
check("the old connection is closed", closed)
b.send("LOGIN ann"); r=b.until("WELCOME ann") ; check("its name is free at once", True)
b.send("OPEN proto"); b.until("OPENED proto"); b.until("DOC ")
check("an edit sent on the old connection is not applied", b.get()[1]==["one","two"])
w.send("WHO"); who=w.until("USERS"); rows=[w.line() for _ in range(int(who[-1].split()[1]))]
check("the room saw ann leave and come back, once", sum(l.startswith("LEAVE ann") for l in who)==1 and
      sum(l.startswith("ann ") for l in rows)==1, (who,rows))
for x in (a,b,w): x.close()
kill(); start()
b=C(); b.send("SESSION tok1"); b.until("SESSION ok"); b.send("OPEN proto"); b.until("OPENED proto"); b.until("DOC ")
check("RESUME still knows after the server was killed and restarted", "RESUME 1" in b.get("RESUME")[0]); b.close()

# ---- 2. bots through a proxy that cuts connections ----
PROXY=12399; cutting=True; rnd=random.Random(5); cuts=0
lst=socket.socket(); lst.setsockopt(socket.SOL_SOCKET,socket.SO_REUSEADDR,1); lst.bind(("127.0.0.1",PROXY)); lst.listen(50)
def relay(c):
    global cuts
    try: s=socket.create_connection(("127.0.0.1",12345))
    except OSError: c.close(); return
    end=time.time()+rnd.uniform(.15,.6)
    try:
        while True:
            ready,_,_=select.select([c,s],[],[],.02)
            cut=cutting and time.time()>end
            for x in ready:
                d=x.recv(1<<16)
                if not d: return
                if cut: d=d[:rnd.randint(0,len(d))]          # perhaps half a message
                (s if x is c else c).sendall(d)
            if cut: cuts+=1; return
    except OSError: pass
    finally: c.close(); s.close()
def accept():
    while True:
        try: c,_=lst.accept()
        except OSError: return
        threading.Thread(target=relay,args=(c,),daemon=True).start()
threading.Thread(target=accept,daemon=True).start()
c=C(); c.send("NEW cut","INS 0 |"); c.until("APPLY"); c.close()
KEYS=1500; WHO="ABCD"
bots=[subprocess.Popen([HELPERS+"/sync_bot",f"w{ch}","cut",str(KEYS),str(ord(ch)),"write",ch],stdin=subprocess.PIPE,
      stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True,env=dict(os.environ,BOT_PORT=str(PROXY))) for ch in WHO]
done=[]
ts=[threading.Thread(target=lambda b=b: done.append(b.stdout.readline().strip())) for b in bots]
[t.start() for t in ts]
for _ in range(3): time.sleep(1); kill(); time.sleep(.2); start()
end=time.time()+8
while time.time()<end and any(t.is_alive() for t in ts): time.sleep(.1)
cutting=False                                                # let the rest get through
[t.join(120) for t in ts]
check("all bots finished", done==["DONE"]*4, (done,[b.poll() for b in bots]))
time.sleep(4)                                                # time to notice a connection that died silently
outs=[b.communicate(input="",timeout=30)[0].split("\n") for b in bots]
stats=[o[0].split() for o in outs]; num=lambda st,k:int(st[st.index(k)+1])
c=C(); c.send("OPEN cut"); c.until("OPENED cut"); c.until("DOC "); text=c.get()[1]; c.close()
typed={ch:"".join(text).count(ch) for ch in WHO}
want={ch:KEYS-num(st,"SPLITS")-num(st,"JOINS")-typed[ch] for ch,st in zip(WHO,stats)}
total=sum(num(st,"RECONNECTS") for st in stats)
check(f"4 writers, {cuts} cuts, 3 server crashes, {total} reconnects: every character there exactly once",
      len("".join(text))==1+sum(typed.values()) and all(0<=v<=KEYS*.02 for v in want.values()), want)
check("every writer's copy == server", all(o[1:1+len(text)]==text and num(st,"LINES")==len(text) for o,st in zip(outs,stats)), stats)
check("enough reconnects to mean something, nothing given up", total>=12 and all(num(st,"LOST")==0 for st in stats), stats)
lst.close()

# ---- 3. the editor ----
def editor():
    pid,fd=pty.fork()
    if pid==0:
        os.environ["TERM"]="xterm"; os.execv("./editor",["./editor","-P","127.0.0.1","alice","trip"])
    fcntl.ioctl(fd,termios.TIOCSWINSZ,struct.pack("HHHH",24,100,0,0)); return pid,fd
pid,fd=editor(); screen=b""
def pump(t=.5):
    global screen
    end=time.time()+t
    while time.time()<end:
        if select.select([fd],[],[],.05)[0]:
            try: screen+=os.read(fd,65536)
            except OSError: return
def keys(s,t=.4): os.write(fd,s.encode()); pump(t)
def wait_screen(what, t=20):
    end=time.time()+t
    while what not in screen and time.time()<end: pump(.1)
    return what in screen
def doc():
    c=C(); c.send("OPEN trip"); c.until("OPENED trip"); c.until("DOC "); r=c.get()[1]; c.close(); return r
def wait_doc(want, t=20):
    end=time.time()+t
    while time.time()<end:
        pump(.2)
        if doc()==want: return True
    return False
pump(1.5); keys("first line\rsecond line")
check("editor: text typed", wait_doc(["first line","second line"]), doc())
screen=b""; kill()
check("editor: notices and says so", wait_screen(b"Connection lost") and wait_screen(b"OFFLINE"), screen[-400:])
keys("!\roffline text"); keys("\x13")                         # goes on typing; Ctrl+S needs the server
check("editor: server commands explain themselves offline", b"needs the server" in screen, screen[-400:])
start()
b=C(); b.send("LOGIN bob","OPEN trip"); b.until("OPENED trip"); b.send("CINS 0 0 >> ","INS 1 from bob"); b.close()
check("editor: comes back and merges", wait_doc([">> first line","from bob","second line!","offline text"], 30), doc())
keys("Z"); check("editor: cursor still at the same text", wait_doc([">> first line","from bob","second line!","offline textZ"]), doc())
c=C(); c.send("OPEN trip"); c.until("OPENED trip"); c.until("DOC "); c.send("WHO"); n=int(c.until("USERS")[-1].split()[1])
rows=[c.line() for _ in range(n)]; c.close()
check("editor: is alice again", any(l.startswith("alice ") for l in rows), rows)
# A server that stops answering without closing the connection.
screen=b""; srv.send_signal(signal.SIGSTOP)
check("editor: notices a silent server", wait_screen(b"Connection lost", 30), screen[-300:])
keys("Y"); srv.send_signal(signal.SIGCONT)
check("editor: recovers, with the edit applied once", wait_doc([">> first line","from bob","second line!","offline textZY"], 40), doc())
pump(2); screen=b""; kill(); wait_screen(b"OFFLINE"); keys("lost"); screen=b""; keys("\x11")
check("editor: Ctrl+Q offline with unsent changes asks first", b"Ctrl+Q again" in screen and os.waitpid(pid,os.WNOHANG)[0]==0, screen[-300:])
os.write(fd,b"\x11"); p=0; end=time.time()+20   # by the clock, as in test_editor.py
while time.time()<end:
    p,st=os.waitpid(pid,os.WNOHANG)
    if p: break
    pump(.1); time.sleep(.05)
check("editor: second Ctrl+Q quits, reporting the loss", p==pid and os.WEXITSTATUS(st)==1, (p,st))
start(); srv.send_signal(signal.SIGINT); srv.wait(20)
LOG.seek(0); log=LOG.read()
check("no sanitizer or storage errors", "Sanitizer" not in log and "[STORAGE] " not in log, log[-1500:])
finish()

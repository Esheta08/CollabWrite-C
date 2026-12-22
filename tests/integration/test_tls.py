"""Encrypted connections: the server's certificate, clients remembering its key, and the editor reconnecting over TLS."""
from common import *
import atexit, socket, ssl, subprocess, time, signal, os, shutil, select, pty, fcntl, termios, struct, stat
DB=SP+"/t.db"; DICT=SP+"/dict.txt"; CERT=SP+"/t-cert.pem"; KEY=SP+"/t-key.pem"
HOME=SP+"/home"; KNOWN=HOME+"/.collabwrite/known_servers"
shutil.copy("SourceCode/words.txt", DICT); os.makedirs(HOME, exist_ok=True)
os.environ["HOME"]=HOME; os.environ.pop("COLLABWRITE_KNOWN_SERVERS", None)
LOG=open(SP+"/server.log","w+")
srv=None
def start(*extra):
    global srv
    pos=LOG.seek(0,2)
    srv=subprocess.Popen([SERVER,"-d",DB,"-w",DICT,*extra],stdout=LOG,stderr=subprocess.STDOUT)
    for _ in range(200):
        try: socket.create_connection(("127.0.0.1",12345)).close(); break
        except OSError: time.sleep(.05)
    LOG.seek(pos); return LOG.read()
atexit.register(lambda: srv and srv.poll() is None and srv.kill())   # if a check raises
def stop(): srv.send_signal(signal.SIGINT); srv.wait(20)
def fingerprint(out):
    return out.split("Key fingerprint: ")[1].split()[0] if "Key fingerprint: " in out else None

CTX=ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT); CTX.check_hostname=False; CTX.verify_mode=ssl.CERT_NONE
class C:
    """A client over TLS; ask() returns the answer to one command."""
    def __init__(self, login=None):
        self.s=CTX.wrap_socket(socket.create_connection(("127.0.0.1",12345))); self.s.settimeout(20); self.buf=b""
        self.ask("")
        if login: self.ask("LOGIN "+login)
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
    def close(self): self.s.close()

def text(doc):
    x=C(); x.ask("OPEN "+doc); r=x.ask("GET"); x.close(); return r[[i for i,l in enumerate(r) if l.startswith("DOC ")][-1]+1:]
def wait_text(doc, want, t=30):
    end=time.time()+t
    while True:
        r=text(doc)
        if r==want or time.time()>end: return r

# ---- the server's certificate ----
out=start()
fp=fingerprint(out)
check("server creates a certificate next to the database", os.path.exists(CERT) and os.path.exists(KEY) and "Created a certificate" in out, out)
check("its key can be read by its owner only", stat.S_IMODE(os.stat(KEY).st_mode)==0o600, oct(os.stat(KEY).st_mode))
check("server prints the key's fingerprint", fp is not None and fp.startswith("SHA256:") and len(fp)==71, out)
a=C("ann"); r=a.ask("INS 0 hello")
check("a TLS 1.3 client can work", a.s.version()=="TLSv1.3" and r and r[-1].startswith("APPLY"), (a.s.version(), r))
big=["line %d %s" % (i, "x"*60) for i in range(3000)]
for i in range(0,3000,500): a.s.sendall("".join("INS %d %s\n" % (i+j, big[i+j]) for j in range(500)).encode())
r=a.ask("GET"); r=r[[i for i,l in enumerate(r) if l.startswith("DOC ")][-1]:]
check("a large reply arrives whole", r[0].startswith("DOC 3001") and r[1:3001]==big, (r[0], len(r)))
a.close()

p=socket.create_connection(("127.0.0.1",12345)); p.sendall(b"LOGIN bob\n"); p.settimeout(15)
got=b""
while True:
    try: d=p.recv(4096)
    except OSError: break
    if not d: break
    got+=d
p.close()
check("a client without TLS is told it must encrypt, then cut off", got.startswith(b"ERR this server only takes encrypted connections") and b"WELCOME" not in got, got)

stop(); out=start()
check("restarted, the server keeps its key", fingerprint(out)==fp and "Created" not in out, out)

# ---- many encrypted clients at once: each connection is read and written by two server threads ----
N=5; OPS=300
x=C(); x.ask("NEW fuzz"); x.close()
env=dict(os.environ, BOT_TLS="1")
bots=[subprocess.Popen([HELPERS+"/sync_bot",f"b{i}","fuzz",str(OPS),str(i+1)],stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True,env=env) for i in range(N)]
done=[b.stdout.readline().strip() for b in bots]
time.sleep(1)
outs=[b.communicate("",timeout=60) for b in bots]
copies=[o.split("\n",1)[1] if "\n" in o else o for o,_ in outs]
check(f"{N} bots editing over TLS all finish", done==["DONE"]*N, (done, [e[-300:] for _,e in outs]))
server_copy="".join(l+"\n" for l in text("fuzz"))
check("... and end with the server's text", all(c==server_copy for c in copies) and len(server_copy)>100, [c[:80] for c in copies]+[server_copy[:80]])

# ---- the command-line client ----
def client(*args, stdin="GET\n", t=20):
    """Run ./client with these commands, giving the answers time to arrive before input ends."""
    p=subprocess.Popen(["./client",*args],stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
    try:
        p.stdin.write(stdin); p.stdin.flush()
        end=time.time()+3
        while p.poll() is None and time.time()<end: time.sleep(.1)
    except BrokenPipeError: pass
    out,err=p.communicate(timeout=t)
    return subprocess.CompletedProcess(p.args, p.returncode, out, err)
r=client("127.0.0.1","cy")
check("client: first connection remembers the server's key", f"First connection to 127.0.0.1: its key {fp} is remembered in {KNOWN}" in r.stdout
      and open(KNOWN).read()==f"127.0.0.1:12345 {fp}\n" and stat.S_IMODE(os.stat(KNOWN).st_mode)==0o600, (r.stdout[:600], r.stderr))
check("client: says it is encrypted", "Connected to server 127.0.0.1:12345 (encrypted)" in r.stdout, r.stdout[:300])
r=client("127.0.0.1","cy")
check("client: the second time, nothing to say", "First connection" not in r.stdout and r.returncode==0, r.stdout[:300])
r=client("-P","127.0.0.1",stdin="",t=20)
check("client -P to an encrypted server doesn't get in", "WELCOME" not in r.stdout, r.stdout[:300])

# ---- the editor ----
class Ed:
    def __init__(self, *argv):
        self.pid,self.fd=pty.fork()
        if self.pid==0: os.environ["TERM"]="xterm"; exe=os.path.abspath("editor"); os.chdir(SP); os.execv(exe,["editor",*argv])
        fcntl.ioctl(self.fd,termios.TIOCSWINSZ,struct.pack("HHHH",24,200,0,0)); self.out=b""; self.status=None
    def pump(self,t=.3):
        end=time.time()+t
        while time.time()<end:
            if select.select([self.fd],[],[],.05)[0]:
                try: self.out+=os.read(self.fd,65536)
                except OSError: time.sleep(.05)
    def wait(self,what,t=30):
        end=time.time()+t
        while what not in self.out and time.time()<end: self.pump(.1)
        ok=what in self.out
        if ok: self.out=b""
        return ok
    def keys(self,s,t=.4): os.write(self.fd,s.encode()); self.pump(t)
    def exited(self,t=20):
        end=time.time()+t
        while time.time()<end:
            wp,st=os.waitpid(self.pid,os.WNOHANG)
            if wp==self.pid:                    # and read what it wrote last
                self.status=os.WEXITSTATUS(st)
                while select.select([self.fd],[],[],.5)[0]:
                    try: d=os.read(self.fd,65536)
                    except OSError: break
                    if not d: break
                    self.out+=d
                return True
            self.pump(.1); time.sleep(.05)
        return False
    def close(self):
        if self.status is None: os.kill(self.pid,9); os.waitpid(self.pid,0)
        os.close(self.fd); time.sleep(.3)

os.remove(KNOWN)
e=Ed("127.0.0.1","dee","trip")
check("editor: tells about the first connection", e.wait(b"First connection to 127.0.0.1"), e.out[-800:])
check("editor: ... and remembers the key", open(KNOWN).read()==f"127.0.0.1:12345 {fp}\n")
e.pump(1); e.keys("over tls"); e.pump(1)
r=wait_text("trip", ["over tls"]); check("editor: typing arrives", r==["over tls"], r)
stop(); e.pump(1); e.keys("\r and back"); out=start()
r=wait_text("trip", ["over tls", " and back"], 40)
check("editor: reconnects after a restart, encrypted again", r==["over tls", " and back"], r)
check("editor: no new-server note when the key is the same", b"First connection" not in e.out, e.out[-500:])

stop(); e.pump(1); e.keys("\r typed meanwhile"); os.remove(CERT); os.remove(KEY); out=start(); fp2=fingerprint(out)
check("editor: stops when the server's key has changed", e.exited(30) and e.status==1, e.status)
check("editor: says why, and what to do", b"different key than before" in e.out and fp2.encode() in e.out and KNOWN.encode() in e.out, e.out[-1000:])
saved=[f for f in os.listdir(SP) if f.startswith("trip.unsent-")]
check("editor: keeps the changes it couldn't send", saved and "typed meanwhile" in open(SP+"/"+saved[0]).read(), saved)
check("editor: none of them reached the new server", text("trip")==["over tls", " and back"], text("trip"))
e.close()
e=Ed("127.0.0.1","dee","trip"); ok=e.exited(20)
check("editor: refuses to start with the changed key", ok and e.status==1 and b"different key than before" in e.out, (e.status, e.out[-400:]))
e.close()
r=client("127.0.0.1")
check("client: refuses the changed key too", r.returncode==1 and "different key than before" in r.stderr and KNOWN in r.stderr, (r.returncode, r.stderr))
os.remove(KNOWN)
r=client("127.0.0.1")
check("client: after removing the old key, connects again", r.returncode==0 and "First connection" in r.stdout, (r.returncode, r.stderr))

# ---- choosing the certificate, or no encryption ----
stop()
r=subprocess.run([SERVER,"-d",DB,"-c",CERT],capture_output=True,text=True)
check("-c needs -k", r.returncode==2, r.stderr)
r=subprocess.run([SERVER,"-d",DB,"-P","-c",CERT,"-k",KEY],capture_output=True,text=True)
check("-P can't go with a certificate", r.returncode==2, r.stderr)
os.remove(KEY); r=subprocess.run([SERVER,"-d",DB],capture_output=True,text=True,timeout=10)
check("a certificate without its key is refused", r.returncode==1 and "missing" in r.stderr, r.stderr)
os.remove(CERT)
out=start("-c",SP+"/own.pem","-k",SP+"/own-key.pem")       # neither exists: made there
check("-c and -k choose where the certificate is", os.path.exists(SP+"/own-key.pem") and not os.path.exists(CERT) and fingerprint(out), out)
stop()
out=start("-P")
check("-P: the server says it isn't encrypting", "Not encrypting connections" in out and "fingerprint" not in out, out)
r=client("127.0.0.1")
check("client: a server that isn't encrypting is explained", r.returncode==1 and "start the client with -P" in r.stderr, r.stderr)
e=Ed("127.0.0.1","dee"); ok=e.exited(20)
check("editor: the same", ok and e.status==1 and b"start the editor with -P" in e.out, (e.status, e.out[-400:]))
e.close()
r=client("-P","127.0.0.1")
check("client -P works with it", r.returncode==0 and "(not encrypted)" in r.stdout and "DOC" in r.stdout, r.stdout[:300])
stop()

LOG.seek(0); log=LOG.read()
check("server logged the refused plain connection", "the client is not encrypting" in log, log[-1500:])
check("no sanitizer or storage errors", "Sanitizer" not in log and "[STORAGE] " not in log, log[-1500:])
finish()

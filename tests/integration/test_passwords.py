"""Passwords: REGISTER, LOGIN and PASSWD; what is stored; upgrading; the editor and the client."""
from common import *
import hashlib, socket, sqlite3, subprocess, time, signal, os, shutil, select, pty, fcntl, termios, struct
DB=SP+"/p.db"; DICT=SP+"/dict.txt"
shutil.copy("SourceCode/words.txt", DICT)
LOG=open(SP+"/server.log","w+")
srv=None
def start():
    global srv
    srv=subprocess.Popen([SERVER,"-P","-d",DB,"-w",DICT],stdout=LOG,stderr=subprocess.STDOUT)
    for _ in range(200):
        try: socket.create_connection(("127.0.0.1",12345)).close(); return
        except OSError: time.sleep(.05)
def stop(): srv.send_signal(signal.SIGINT); srv.wait(20)

class C:
    def __init__(self):
        self.s=socket.create_connection(("127.0.0.1",12345)); self.s.settimeout(20); self.buf=b""
        self.name=self.until("WELCOME ").split()[1]; self.until("OPENED ")
    def send(self, l): self.s.sendall((l+"\n").encode())
    def line(self):
        while b"\n" not in self.buf:
            d=self.s.recv(1<<16)
            if not d: raise EOFError
            self.buf+=d
        l,self.buf=self.buf.split(b"\n",1); return l.decode()
    def until(self, *prefixes):
        while True:
            l=self.line()
            if l.startswith(prefixes): return l
    def ask(self, cmd): self.send(cmd); return self.until("ERR ","WELCOME ","REGISTERED ","PASSWORD ")
    def close(self): self.s.close(); time.sleep(.3)

start()
a=C()
check("guests can't register", a.ask("REGISTER password1").startswith("ERR names starting with 'guest'"))
a.ask("LOGIN ann")
check("bad passwords refused", all(a.ask("REGISTER "+p).startswith("ERR passwords are 8-128") for p in ("","short","with a space","x"*129)))
check("nothing to change yet", "has no password" in a.ask("PASSWD password1 password2"))
check("REGISTER", a.ask("REGISTER first-secret")=="REGISTERED ann")
check("REGISTER again refused", "already has a password" in a.ask("REGISTER other-secret"))
check("LOGIN as the current user needs no password", a.ask("LOGIN ann")=="WELCOME ann")
b=C()
check("the right password doesn't take a name in use", b.ask("LOGIN ann first-secret")=="ERR name 'ann' is already in use")
a.close()
check("LOGIN without password refused", b.ask("LOGIN ann")=="ERR password needed for 'ann'")
t=time.time(); r=b.ask("LOGIN ann first-secreT")
check("wrong password refused, slowly", r=="ERR wrong password" and time.time()-t>=1, r)
b.send("WHO"); b.until("USERS"); r=b.line(); check("still a guest afterwards", r.startswith(b.name+" "), r)
check("other names stay free", b.ask("LOGIN bea")=="WELCOME bea")
check("password for an unprotected name refused", b.ask("LOGIN cat some-password").startswith("ERR 'cat' has no password"))
check("right password accepted", b.ask("LOGIN ann first-secret")=="WELCOME ann")
check("PASSWD needs the old one", b.ask("PASSWD wrong-secret second-secret")=="ERR wrong password")
check("PASSWD refuses bad new ones", b.ask("PASSWD first-secret no").startswith("ERR passwords are"))
check("PASSWD", b.ask("PASSWD first-secret second-secret")=="PASSWORD changed")
b.send("INS 0 hi"); b.until("APPLY"); b.close(); stop(); start()
a=C()
check("after a restart only the new password works", a.ask("LOGIN ann first-secret")=="ERR wrong password" and
      a.ask("LOGIN ann second-secret")=="WELCOME ann")
a.close()

m=C(); out=[]
try:
    for i in range(7): out.append(m.ask(f"LOGIN ann guess-{i}"))
except (EOFError, OSError): pass
check("cut off after 5 wrong passwords", out==["ERR wrong password"]*5, out)
c=C(); d=C(); c.send("LOGIN ann not-this-one"); t=time.time(); d.send("INS 0 x"); d.until("APPLY")
check("a wrong password holds up nobody else", time.time()-t<.8, time.time()-t); c.until("ERR wrong"); c.close(); d.close()

con=sqlite3.connect(DB)
name,salt,h,n=con.execute("SELECT name, salt, hash, iterations FROM accounts").fetchone(); con.close()
check("stored as salted PBKDF2, as Python computes it", (name,len(salt),n)==("ann",16,600000) and
      hashlib.pbkdf2_hmac("sha256",b"second-secret",salt,n,32)==h)
blob=b"".join(open(DB+x,"rb").read() for x in ("","-wal") if os.path.exists(DB+x))
check("no password in the database", b"-secret" not in blob and b"guess-" not in blob)

# ---- terminal programs ----
class Term:
    def __init__(self, *argv):
        self.pid,self.fd=pty.fork()
        if self.pid==0: os.environ["TERM"]="xterm"; os.execv(argv[0],[argv[0],"-P",*argv[1:]])
        fcntl.ioctl(self.fd,termios.TIOCSWINSZ,struct.pack("HHHH",24,110,0,0)); self.out=b""; self.all=b""
    def pump(self,t=.3):
        end=time.time()+t
        while time.time()<end:
            if select.select([self.fd],[],[],.05)[0]:
                try: d=os.read(self.fd,65536)
                except OSError: return
                self.out+=d; self.all+=d
    def wait(self,what,t=20):
        end=time.time()+t
        while what not in self.out and time.time()<end: self.pump(.1)
        ok=what in self.out; self.out=b""; return ok
    def keys(self,s): os.write(self.fd,s.encode()); self.pump()
    def end(self):
        # Wait by the clock: once the program has closed its terminal, pump()
        # returns at once, so counting rounds gave it almost no time to exit.
        end=time.time()+20                    # slower under sanitizers
        while time.time()<end:
            self.pump(.1)
            if os.waitpid(self.pid,os.WNOHANG)[0]: return True
            time.sleep(.05)
        os.kill(self.pid,9); os.waitpid(self.pid,0); return False
def names():
    c=C(); c.send("OPEN default"); c.until("OPENED"); c.send("WHO"); n=int(c.until("USERS").split()[1])
    r=[c.line().split()[0] for _ in range(n)]; c.close(); return r
def wait_name(n,t=25):
    end=time.time()+t
    while time.time()<end:
        if n in names(): return True
        e.pump(.3)
    return False

e=Term("./editor","127.0.0.1","ann")
check("editor: asks for the password", e.wait(b"Password for ann"))
e.keys("bad-password\r"); check("editor: wrong password, asks again", e.wait(b"Wrong password. Password for ann"))
e.keys("second-secret\r"); check("editor: logged in", wait_name("ann"))
srv.send_signal(signal.SIGKILL); srv.wait(); e.wait(b"OFFLINE"); start()
check("editor: logs in again by itself after losing the connection", wait_name("ann"))
srv.send_signal(signal.SIGKILL); srv.wait(); e.wait(b"OFFLINE"); start()
check("editor: and after losing it twice", wait_name("ann") and b"Password for" not in e.out)
e.keys("\x10"); e.keys("PASSWD\r"); e.keys("second-secret\r"); e.keys("third-secret\r"); e.out=b""; e.keys("third-secreT\r")
check("editor: mistyped repeat changes nothing", e.wait(b"the two passwords differ"))
e.keys("\x10"); e.keys("PASSWD\r"); e.keys("second-secret\r"); e.keys("third-secret\r"); e.keys("third-secret\r")
check("editor: PASSWD", e.wait(b"Password changed"))
srv.send_signal(signal.SIGKILL); srv.wait(); e.wait(b"OFFLINE"); start()
check("editor: uses the new password when reconnecting", wait_name("ann"))
e.keys("\x11"); check("editor: quits", e.end())
check("editor: passwords never on screen", b"secret" not in e.all and b"bad-password" not in e.all)

e=Term("./editor","127.0.0.1","dan"); wait_name("dan")
e.keys("\x10"); e.keys("REGISTER\r"); e.keys("dans-secret\r"); e.out=b""; e.keys("dans-secret\r")
check("editor: REGISTER", e.wait(b"now protected"))
e.keys("\x11"); e.end(); a=C()
check("editor: registered password works", a.ask("LOGIN dan dans-secret")=="WELCOME dan"); a.close()

e=Term("./client","127.0.0.1","ann")
check("client: asks for the password", e.wait(b"Password for ann"))
e.keys("third-secret\r"); check("client: logged in", e.wait(b"WELCOME ann"))
e.keys("PASSWD\r"); e.keys("third-secret\r"); e.keys("fourth-secret\r"); e.keys("fourth-secret\r")
check("client: PASSWD", e.wait(b"PASSWORD changed"))
e.keys("LOGIN eve\r"); check("client: name without password", e.wait(b"WELCOME eve"))
e.keys("REGISTER\r"); e.keys("eves-secret\r"); e.keys("eves-secret\r"); check("client: REGISTER", e.wait(b"REGISTERED eve"))
e.keys("QUIT\r"); check("client: quits, passwords never on screen", e.end() and b"secret" not in e.all, e.all[-600:])

# ---- forgotten password, also while the server runs ----
r=subprocess.run([SERVER,"-d",DB,"-r","ann"],capture_output=True,text=True)
new=r.stdout.split("'ann': ")[-1].split("\n")[0]
check("server -r sets a new password", r.returncode==0 and len(new)==16, (r.stdout,r.stderr))
r=subprocess.run([SERVER,"-d",DB,"-r","nobody"],capture_output=True,text=True); check("server -r: no such password", r.returncode==1)
a=C(); check("only the new password works", a.ask("LOGIN ann")=="ERR password needed for 'ann'" and
  a.ask("LOGIN ann fourth-secret")=="ERR wrong password" and a.ask("LOGIN ann "+new)=="WELCOME ann"); a.close(); stop()

# ---- upgrade from v5 ----
con=sqlite3.connect(DB); con.executescript("DROP TABLE accounts; ALTER TABLE documents DROP COLUMN owner; ALTER TABLE documents DROP COLUMN everyone; PRAGMA user_version=5;"); con.close()
start(); a=C(); a.ask("LOGIN ann"); r=a.ask("REGISTER brand-new-one"); a.send("GET"); r2=a.until("DOC"); a.close(); stop()
LOG.seek(0); log=LOG.read()
check("v5 database upgraded, text kept", "from v5 to v8" in log and r=="REGISTERED ann" and r2.startswith("DOC 2 rev 2"), (r,r2))
check("no password in the server's log", "secret" not in log and "guess-" not in log)
check("no sanitizer or storage errors", "Sanitizer" not in log and "[STORAGE] " not in log.replace("[STORAGE] Upgraded",""), log[-1500:])
finish()

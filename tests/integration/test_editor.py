"""Drives ./editor in a pseudo-terminal next to a second user."""
from common import *
# Drive the real ./editor in a pseudo-terminal next to a plain socket user.
import os, pty, socket, subprocess, time, sys, signal, select, shutil
DB=SP+"/ed.db"
for f in (DB, DB+"-wal", DB+"-shm"):
    if os.path.exists(f): os.remove(f)
shutil.copy("SourceCode/words.txt", SP+"/dict8.txt")
srv=subprocess.Popen([SERVER,"-P","-d",DB,"-w",SP+"/dict8.txt"],stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True)
for _ in range(100):
    try: socket.create_connection(("127.0.0.1",12345)).close(); time.sleep(.2); break
    except OSError: time.sleep(.1)

pid, fd = pty.fork()
if pid == 0:
    os.environ["TERM"]="xterm-256color"; os.environ["LINES"]="24"; os.environ["COLUMNS"]="100"
    os.execv("./editor", ["./editor","-P","127.0.0.1","alice","notes"])
screen=b""
def pump(t=.6):
    global screen
    end=time.time()+t
    while time.time()<end:
        r,_,_=select.select([fd],[],[],.05)
        if r:
            try: screen+=os.read(fd,65536)
            except OSError: return
def keys(s, t=.4):
    os.write(fd, s.encode() if isinstance(s,str) else s); pump(t)
def doc():
    s=socket.create_connection(("127.0.0.1",12345)); s.settimeout(.6)
    s.sendall(b"OPEN notes\nGET\n"); out=b""
    try:
        while True:
            d=s.recv(65536)
            if not d: break
            out+=d
    except socket.timeout: pass
    s.close(); t=out.decode(); b=t[t.rindex("DOC "):].split("\n"); n=int(b[0].split()[1]); return b[1:1+n]

pump(1.5)
check("editor starts and creates the named document", b"notes" in screen and b"CollabWrite" in screen, screen[-400:])
keys("Hello wor"); keys("ld\r    indented line\rthird")
time.sleep(.5)
check("typing, Enter and indentation reach the server", doc()==["Hello world","    indented line","third"], doc())

# someone else edits at the same time
bob=socket.create_connection(("127.0.0.1",12345)); bob.settimeout(.3)
bob.sendall(b"LOGIN bob\nOPEN notes\n"); time.sleep(.3)
screen=b""; pump(.6)
bob.sendall(b"INS 0 bob was here\n"); pump(.8)
check("bob's line shows up in alice's editor", b"bob was here" in screen, screen[-500:])
check("bob appears in the title bar", b"bob" in screen)
keys("!")                                    # alice still on 'third', now line 3
time.sleep(.4)
check("alice's cursor followed her line when bob inserted above", doc()==["bob was here","Hello world","    indented line","third!"], doc())

keys("\x1bOA\x1bOH", .3); keys("\x7f")   # up twice, Home, Backspace: join with previous line
time.sleep(.4)
check("Backspace at line start joins lines", doc()==["bob was here","Hello world    indented line","third!"], doc())
keys("\x0b"); time.sleep(.4)                  # Ctrl+K deletes the line
check("Ctrl+K deletes the line", doc()==["bob was here","third!"], doc())
keys("\x1a"); time.sleep(.4)                  # Ctrl+Z undo
check("Ctrl+Z undoes it", doc()==["bob was here","Hello world    indented line","third!"], doc())
screen=b""; keys("\x13", .8)            # Ctrl+S snapshot
def versions():
    s=socket.create_connection(("127.0.0.1",12345)); s.settimeout(.6); s.sendall(b"OPEN notes\nVERSIONS\n"); out=b""
    try:
        while True:
            d=s.recv(65536)
            if not d: break
            out+=d
    except socket.timeout: pass
    s.close(); return out.decode()
check("Ctrl+S saves a version", "v1 " in versions() and b"SNAPSHOT alice v1" in screen, (versions(), screen[-300:]))
keys("\x10"); keys("VERSIONS\r", .7)          # Ctrl+P command prompt
check("Ctrl+P VERSIONS shows the list", b"v1" in screen and b"VERSIONS" in screen)
keys("q")                                     # close overlay
keys("\x1b[1;5Pzz\x7f\x7f"); time.sleep(.3)    # unknown key (Ctrl+F1) must not type "[1;5P"
check("unknown escape sequences are ignored", doc()[-1]=="third!", doc())
# autocomplete: type a prefix, Tab
keys("\x1bOB\x05 hap", .8); keys("\t", .5); time.sleep(.3)
last=doc()[-1]
check("Tab accepts an autocomplete suggestion", last.startswith("third! hap") and len(last) > len("third! hap"), last)
# Typing on the same line as someone else: both keep their text.
keys("\x05\rabc"); time.sleep(.4)            # End, Enter, type on a new last line
n=len(doc())-1
check("new line typed", doc()[-1]=="abc", doc())
bob.sendall(f"CINS {n} 0 XY\n".encode())      # bob types at the start of alice's line
pump(.6)
keys("d"); time.sleep(.4)
check("bob's text before alice's cursor: both kept, alice's cursor stayed put", doc()[-1]=="XYabcd", doc()[-1])
keys("\x7f\x7f"); time.sleep(.4)             # Backspace twice: deletes alice's "cd"
check("Backspace deletes the right characters after bob's insert", doc()[-1]=="XYab", doc()[-1])
# Enter and Backspace-join while bob types on the same lines: nobody's text is lost.
def rev_now():
    s=socket.create_connection(("127.0.0.1",12345)); s.settimeout(.6); s.sendall(b"OPEN notes\nGET\n"); out=b""
    try:
        while True:
            d=s.recv(65536)
            if not d: break
            out+=d
    except socket.timeout: pass
    s.close(); t=out.decode(); return int(t[t.rindex("DOC "):].split("\n")[0].split()[3])
r=rev_now()
keys("\x1bOD\x1bOD\r"); time.sleep(.4)       # Left twice, Enter: "XY" / "ab"
bob.sendall(f"@{r} CINS {n} 4 !\n".encode())    # bob, not having seen the Enter, types at the end of "XYab"
pump(.6)
keys("c"); time.sleep(.4)
check("Enter splits the line and bob's text follows to the new line", doc()[-2:]==["XY","cab!"], doc()[-2:])
r=rev_now()
keys("\x01\x7f"); time.sleep(.4)              # Home, Backspace: join with "XY"
bob.sendall(f"@{r} CINS {n+1} 0 _\n".encode())  # bob types at the start of the line alice just joined
pump(.6)
keys("Z"); time.sleep(.4)
check("Backspace joins the lines and bob's text lands in the joined line, alice's cursor kept its place",
      doc()[-1]=="XY_Zcab!" and len(doc())==n+1, doc()[-2:])
keys("\x11", .5)                              # Ctrl+Q
# Wait by the clock: once the editor has closed its terminal, pump() returns at
# once, so counting rounds gave it almost no time to finish exiting.
wp, st, end = 0, 0, time.time()+20             # slower under sanitizers
while time.time() < end:
    wp, st = os.waitpid(pid, os.WNOHANG)
    if wp == pid: break
    pump(.1); time.sleep(.05)
check("Ctrl+Q exits cleanly", wp==pid and os.WEXITSTATUS(st)==0, (wp, st))
bob.close()
srv.send_signal(signal.SIGINT); out,_=srv.communicate(timeout=10)
check("no sanitizer reports", "Sanitizer" not in out, out[-1500:])
finish()

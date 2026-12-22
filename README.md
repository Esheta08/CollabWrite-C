# CollabWrite-C
CollabWrite-C: Real-Time Collaborative Editor in C, aims to build a lightweight
collaborative text editor that allows multiple users to edit a shared document in real time over a LAN.
Unlike existing large-scale solutions such as Google Docs, this project focuses on implementing the
core mechanisms—text editing structures, networking, and synchronisation—completely in C for
educational and experimental use. The editor uses efficient data structures (linked lists, stacks, buffers, tries)
to handle text modifications, provides undo/redo capabilities, and keeps every client consistent by having the
server apply all edits in a single order under a lock, adjusting edits made against an older
revision with a simplified Operational Transformation (OT). By integrating socket
programming, POSIX threads, and synchronisation primitives, the system supports multiple users
editing simultaneously while preserving correctness. The project blends theoretical data structure
concepts with practical system-level programming to create a functional collaborative tool that
demonstrates how real-time editors work under the hood.

## Quick start

Two people editing one document on one machine, in three terminals:

```bash
# 1. Install the libraries (macOS: brew install openssl; Debian/Ubuntu below) and build
sudo apt install build-essential libsqlite3-dev libncurses-dev libssl-dev
git clone https://github.com/Esheta08/CollabWrite-C.git
cd CollabWrite-C
make
```

```bash
# 2. Terminal 1: start the server (keep it running; Ctrl+C stops it)
./server
```

```bash
# 3. Terminal 2: alice opens the document "notes" (it is created the first time)
./editor 127.0.0.1 alice notes
```

```bash
# 4. Terminal 3: bob opens the same document
./editor 127.0.0.1 bob notes
```

Type in either window and the text appears in the other. The first connection prints the
server's key fingerprint and remembers it (see [Encryption](#encryption)). In the editor, Ctrl+G
shows help, Ctrl+Z / Ctrl+Y undo and redo your own changes, Ctrl+S saves a version, and Ctrl+Q
quits. To protect your name, press Ctrl+P and type `REGISTER`. To edit from another computer on
the LAN, use the server's IP address in place of `127.0.0.1`.

## Build

Requires a C compiler, POSIX threads, SQLite 3, ncurses and OpenSSL 3 or later (macOS or Linux).
macOS ships SQLite and ncurses; get OpenSSL with `brew install openssl` (the Makefile finds it
through Homebrew). On Debian/Ubuntu install them all with
`sudo apt install libsqlite3-dev libncurses-dev libssl-dev`.

```bash
make            # builds ./server, ./client and ./editor
make tsan       # build with ThreadSanitizer (finds data races)
make asan       # build with AddressSanitizer (finds memory bugs)
make clean
```

## Tests

```bash
make test        # build, then run every test (about 4 minutes)
make test-tsan   # the same on a ThreadSanitizer build
make test-asan   # the same on an AddressSanitizer build
python3 tests/run_tests.py editor revisions   # only tests whose name contains a word
```

`tests/unit` holds C tests of the line diff, password hashing (against published results), the OT rules (random cases for line, character
and split/join edits, checked against line and character identities, plus a check that the
server's and the clients' rules give the same text for every pair of edits) and the editor's
sync module (random interleavings of four editors and a simulated server, also with connections
being cut, which must all end with the same text and every typed character exactly once). `tests/integration` holds Python scripts that start a real server on port 12345 with
a database in a temporary folder: documents and storage, users and presence, passwords, owners and sharing, versions, revisions
and conflicts, a client that stops reading, sync bots editing at once (including four typing into
one line, and four typing, pressing Enter and joining lines in one document, where no keystroke
may be lost), bots and the editor losing their connections while the server is killed and
restarted, and the full-screen editor driven through a pseudo-terminal. Each test also fails if the server's log has a sanitizer report.

The tests need Python 3 and a free port 12345, so stop any server you are running first.
GitHub Actions (`.github/workflows/tests.yml`) runs all three variants on Linux and
`make test` on macOS for every push and pull request.

## Run

Run both from the project root so they find `SourceCode/words.txt`.

```bash
./server                    # listens on port 12345, encrypted (see below)
./server -d notes.db -w SourceCode/words.txt   # pick the database / dictionary
./client                    # connects to 127.0.0.1 as a guest
./client 127.0.0.1 alice    # connects and logs in as alice
./client 192.168.1.20 bob   # connects to another machine on the LAN
./editor 127.0.0.1 alice notes   # full-screen editor on document "notes" (created if missing)
```

Stop the server with Ctrl+C.

## Encryption

Connections are encrypted with TLS 1.3, so passwords and text can't be read on the way.

- The first time the server starts, it makes a certificate and its key next to the database
  (`collabwrite-cert.pem`, and `collabwrite-key.pem` which only you can read) and uses them from
  then on. `-c cert.pem -k key.pem` uses others instead. At every start it prints the key's
  fingerprint: `[TLS] Encrypting connections. Key fingerprint: SHA256:...`
- Nobody vouches for that certificate, so the editor and the client check the server the way SSH
  does: the first time they connect to an address, they show the server's fingerprint and remember
  it in `~/.collabwrite/known_servers` (or the file named by `$COLLABWRITE_KNOWN_SERVERS`). Compare
  it with the one the server printed. From then on a server at that address with another key is
  refused, in case someone is pretending to be it; the editor stops and saves the changes it
  hadn't sent to `<document>.unsent-N.txt`. If the server really has a new key (its files were
  deleted, say), remove its line from `known_servers`. To trust a server before the first
  connection, add the line yourself: `<ip>:12345 SHA256:...`.
- `./server -P` doesn't encrypt; then start the editor and the client with `-P` too
  (`./editor -P 127.0.0.1 alice notes`). Each side says what to do if the other one differs. The
  tests use `-P`, except `test_tls.py`.

## Full-screen editor

`./editor [-P] [server-ip] [name] [document]` opens a document in the terminal. Everyone's changes
appear as they happen; the title bar shows the document, its revision, whether your changes have
reached the server ("saving..." / "saved") and who else is there, and a letter in the margin
marks the line each of them is on.

| Key | Action |
|-----|--------|
| Arrows, Home/End (Ctrl+A/Ctrl+E), PgUp/PgDn | move |
| Enter / Backspace / Delete | split / join lines |
| Tab | accept the suggested word shown at the bottom (otherwise 4 spaces) |
| Ctrl+K | delete the current line |
| Ctrl+S | save a version (`SNAP`) |
| Ctrl+Z / Ctrl+Y | undo / redo your own changes |
| Ctrl+W | who is here, and on which line |
| Ctrl+P | run any server command, e.g. `VERSIONS`, `DIFF 1`, `RESTORE 2`, `HISTORY 20`, `OPEN notes`; replies with several lines open in a scrollable box |
| Ctrl+G | help |
| Ctrl+Q | quit |

Text is ASCII. Typing and deleting characters are sent as character edits (`CINS`/`CDEL`),
Enter as `SPLIT` and Backspace at the start of a line (or Delete at its end) as `JOIN`, so two
people typing on the same lines both keep what they typed. The editor keeps its own copy
of the document, so typing never waits for the network: `SourceCode/doc_sync.c` applies your
edits at once, combines keystrokes that are still waiting to be sent, sends them one at a time
as `@<rev>` edits, and adjusts incoming changes against the ones still on their way, using the
mirror image of the server's rules, so every copy ends up with the same text. If it ever finds
itself out of step it reloads the document with `GET` and merges what you typed meanwhile.

**Losing the connection.** If the server stops or the network fails, the title bar shows
"OFFLINE" with the number of unsent changes, and you can go on typing. The editor keeps trying to
reconnect (after 1, 2, 4 ... at most 10 seconds), also when the server has gone silent for 15
seconds without closing the connection. Once back, it compares the document with the last text
it had from the server, adjusts your unsent changes to what others did meanwhile, and sends them.
Each change is applied exactly once, even if the connection broke while one was on its way.
Text you typed on a line that someone deleted meanwhile is kept, at the start of the line after it.
Undo, saving versions and other commands need the server. Unsent changes exist only in the
running editor: Ctrl+Q asks before losing them.

## Documents and storage

The server keeps any number of named documents in a SQLite database (`collabwrite.db` by default).
Every edit is saved before it is shown to anyone, so documents survive a server restart.

- Each client has one document open at a time; edits are only sent to clients with the same document open.
- A new connection starts in the document called `default`.
- `NEW <name>` creates a document and `OPEN <name>` switches to one; the server replies with its full text.
- Every change (including undo and redo) is logged with its author and time; `HISTORY` shows the latest ones.

## Users and presence

- Each connection gets a name: `guestN` until it sends `LOGIN <name>`. Names must be unique among
  connected users and use 1-32 letters, digits, `_`, `-` or `.`.
- Clients in the same document are told when someone joins (`JOIN`), leaves (`LEAVE`) or renames (`RENAME`).
- Every edit message names its author (`APPLY alice INS 0 hello`), and the author is saved with the line.
- Each user has a cursor (the line they are on). It moves to the line you edit, can be set with
  `CURSOR <line>`, and shifts automatically when someone inserts or deletes lines above it.
  `WHO` lists everyone in the document with their cursor.
- `REGISTER` protects your user name with a password: from then on `LOGIN` needs it, and the
  editor and the client ask for it without showing it. `PASSWD` changes it. Names that nobody has
  registered stay free for anyone. After 5 wrong passwords the server closes the connection.
- Only a salted, slow hash of each password is stored (PBKDF2-HMAC-SHA256, 600,000 rounds). If
  someone forgets theirs, `./server [-d collabwrite.db] -r <user>` sets a new random one and
  prints it, also while the server is running; they can then change it with `PASSWD`.
- `BLAME` shows who last changed each line and when.

## Owners and sharing

- A document created by someone who logged in with a password is theirs, and private: at first
  only they can open it. Documents created by anyone else are open to everyone, as are those made
  before this feature existed, and `default` always is.
- The owner decides who else gets in: `SHARE bob edit`, `SHARE bob read`, `SHARE bob none`, or
  `SHARE everyone read`. Someone with both a personal and an `everyone` share has the better of the two.
  You can only share with names that have a password, since anyone can use the others.
- `SHARES` shows who may do what. `LIST` leaves out documents you can't open.
- `CLAIM` makes you the owner of a document that has none. The first to ask gets it, and others can
  still edit it until you change that with `SHARE everyone none`.
- The owner can also:
  - `RENAME <new name>`: everyone in the document gets `RENAMED <old> <new>`, and the editor carries
    on under the new name. History, versions, sharing and undo go with it, and the old name is free.
  - `GIVE <user>`: makes someone with a password the owner. You keep the right to edit, as if
    shared with `SHARE <you> edit`, which the new owner can change.
  - `DELETE <name>`: deletes the open document with its history, versions, sharing and undo
    histories. You have to type its name, so as not to delete the wrong one. Everyone in it gets
    `DELETED <name> <user>`, and their editors move to `default` (saving unsent changes to a file,
    as below). There is no way to get a deleted document back.
  - A document without an owner has to be claimed (`CLAIM`) before it can be renamed or deleted, and
    `default` never can be.
- Changes apply at once, also to people who have the document open: no edit of theirs is accepted
  after it. The editor shows "READ ONLY" or "NO ACCESS". If it still had unsent changes, it
  saves your copy as `<document>.unsent-1.txt` in the current folder.
- New words from documents that not everyone can read are not added to the shared suggestions.

## Versions

- `SNAP [label]` saves the current text as a version (`v1`, `v2`, ... per document), stored in the database.
- Versions form a tree. Each new version is a child of the document's *current* version: the one
  last saved or restored. Restoring an old version and saving again starts a new branch.
  `VERSIONS` prints the tree, children indented under their parent.
- `DIFF <a> [b]` compares two versions, or a version with the current text. It uses the longest
  common subsequence of lines, like the Unix `diff` tool.
- `RESTORE <v>` changes the text back to version v. The text being replaced is saved as a new version
  first, so nothing is lost; restore that version to go back. Clients see the change as ordinary
  `APPLY` messages. Undo/redo history is cleared by a restore.

Tables: `documents` (name, revision), `lines` (current text, one row per line) and
`operations` (the change log). You can inspect them with `sqlite3 collabwrite.db`.

## Revisions and conflicting edits

Every change to a document gets the next revision number. The server sends it in every
`APPLY <rev> ...` message, and in `OPENED` and `DOC` replies.

A plain `INS`, `DEL` or `UPD` uses positions in the server's *current* text. A client that edits
its own copy while changes are still arriving should instead say which revision its position refers
to: `@<rev> INS <pos> <text>` (also `@<rev> DEL <pos>` and `@<rev> UPD <pos> <text>`).
The server then adjusts the position for every change made after that revision, in order
(simplified Operational Transformation; the rules are in `SourceCode/ot.h`):

- a line inserted at or above your position moves you down one line;
- a line deleted above your position moves you up one line;
- if the line you meant to delete or update was deleted, your edit is dropped and you get
  `CONFLICT dropped ...` (the other user's delete already reached you as an `APPLY`);
  any other `@rev` edit that can't be applied (revision too old or too new, position out of
  range) also gets `CONFLICT dropped ...`, never a plain `ERR`;
- if you and someone else both updated the same line, yours is applied last and you get
  `CONFLICT overwrote ...`.

Edits within a line, `CINS <line> <col> <text>` (insert text at a column) and
`CDEL <line> <col>` (delete one character), are adjusted the same way, by column as well as
by line, so concurrent typing on one line is merged rather than overwritten:

- text inserted at or before your column moves you right by its length; a character deleted
  before your column moves you left by one;
- if you both insert at the same column, the text that reached the server first comes first;
- deleting a character someone else already deleted is dropped (`CONFLICT dropped ... that
  character was already deleted`);
- typing on a line that was deleted or replaced as a whole (`UPD`, which is also what
  `RESTORE` sends) is dropped, and a `UPD` of a line overwrites typing on it.

Example: Alice and Bob both see `hello world` at revision 1. Bob types a comma after `hello`
(`@1 CINS 0 5 ,`, revision 2). Alice, not having seen it, adds `!` at the end (`@1 CINS 0 11 !`).
The server moves her `!` to column 12, and the line is `hello, world!`.

Character edits are saved as an update of the whole line, so `HISTORY` shows them as `UPD`.

Splitting and joining lines have their own edits too: `SPLIT <line> <col>` breaks a line at a
column (what Enter does) and `JOIN <line>` appends the next line to it (Backspace at the start
of a line). They are adjusted like inserting and deleting a line-break character, so text typed
at the same moment stays on its side of the break:

- text typed after the split column moves to the new line; typing on a line that gets joined
  onto the one above moves to that line, after its text;
- two Enters at the same place make an empty line between; joining lines someone else already
  joined is dropped;
- a `DEL` or `UPD` of a line that was split or joined, and a `SPLIT` or `JOIN` of a line that
  was deleted or replaced, are dropped (an editor that already made such an edit reloads the
  document and merges it, with anything else it had not sent yet). So is a `JOIN` of two lines that someone inserted
  a line between.

Example: both see `hello world` at revision 1. Bob presses Enter after `hello` (`@1 SPLIT 0 5`).
Alice, not having seen it, adds `!` at the end of the line (`@1 CINS 0 11 !`). The server moves her
`!` to line 1, column 6: the lines are `hello` and ` world!`.

Example: Alice and Bob both have revision 7 with three lines. Bob deletes line 0 (revision 8).
Alice, not having seen that yet, sends `@7 UPD 2 hello`. The server turns it into `UPD 1 hello`,
which is still the line Alice meant.

### Undo and redo

`UNDO` and `REDO` work on your own changes only. Everyone has their own history in each
document, so undoing never takes back what someone else wrote, even if they wrote it after you.

- A history follows everyone's later changes. If Bob inserts lines above the line you changed,
  `UNDO` still finds it. Typing a word is undone in one go, and so is a run of Backspace or
  Delete presses. Undoing an Enter joins the lines again, and undoing a join splits them.
- Undoing typing deletes the characters one by one (`APPLY ... CDEL`, one revision each), so
  other people's typing on that line merges as usual. Everything else is one `APPLY`, the same
  as the edit it reverses (`INS`, `DEL`, `UPD`, `CINS`, `SPLIT` or `JOIN`).
- Some changes can't be undone any more. If the line you inserted has since been deleted, the
  change is skipped and the next `UNDO` goes to the one before. If someone has changed the text
  since, you get `ERR can't undo your last change: that line has been changed since. ...`.
  Nothing is changed, the change is skipped, and `UNDO` again goes to the one before.
- A new change of your own clears your redo list. Each user can undo their last 100 changes
  in each document.
- Histories are saved with the document, so they survive a server restart, even a crash.
  Changes made since an entry was last saved are applied to it when it is loaded. Automatic
  guest names (`guest3`) are given out again after a restart, so their histories are not kept.
- `RESTORE` clears everyone's history in that document.

The server remembers the last 1024 changes of each document (and only changes since it started);
an older revision gets `CONFLICT dropped ... too old; send GET to resync`.

The sender of an applied `@rev` edit gets `ACK <rev> <op> <pos> [<col>]` (with the final position;
for `JOIN`, the column is where the two lines now meet)
instead of its own `APPLY`; everyone else gets the `APPLY`. So a client keeping its own copy
receives an `APPLY` only for changes it has not made itself, including the results of its own
`UNDO`, `REDO` and `RESTORE`, which are sent to everyone as `APPLY`. To keep this correct, a
client should have at most one `@rev` edit waiting at a time: send the next one after the `ACK`
or `CONFLICT dropped` for the previous one, using the newest revision it has seen.

Text after the position is taken as-is after a single space, so `INS 0     indented` keeps
its leading spaces.

## Protocol

Each command is one line of text ending in `\n`, sent over TLS (or as it is, with `-P`). Positions are 0-based line numbers, and
columns are 0-based character positions within a line.
Document names are 1-64 letters, digits, `_`, `-` or `.`.

| Client sends | Server reply |
|---|---|
| `INS <pos> <text>` | `APPLY <rev> <user> INS <pos> <text>` to clients in the same document |
| `DEL <pos>` | `APPLY <rev> <user> DEL <pos>` to clients in the same document |
| `UPD <pos> <text>` | `APPLY <rev> <user> UPD <pos> <text>` to clients in the same document |
| `CINS <pos> <col> <text>` | `APPLY <rev> <user> CINS <pos> <col> <text>` to clients in the same document |
| `CDEL <pos> <col>` | `APPLY <rev> <user> CDEL <pos> <col>` to clients in the same document |
| `SPLIT <pos> <col>` | `APPLY <rev> <user> SPLIT <pos> <col>` to clients in the same document |
| `JOIN <pos>` | `APPLY <rev> <user> JOIN <pos> <col>` (col: the length of line pos before the join) to clients in the same document |
| `@<rev> INS/DEL/UPD/CINS/CDEL/SPLIT/JOIN ...` | as above, with the position adjusted for changes since `<rev>`, except that the sender gets `ACK <rev> <op> <pos>` instead of the `APPLY`; or `CONFLICT dropped ...` to the sender only; may also send `CONFLICT overwrote ...` to the sender |
| `UNDO` / `REDO` | undo / redo your own last change: `APPLY <rev> <user> INS/DEL/UPD/CINS/CDEL/SPLIT/JOIN ...` (several `CDEL`s for typing) to clients in the same document; or `ERR nothing to undo`, or `ERR can't undo your last change: ...` to the sender only |
| `SNAP [label]` | `SNAPSHOT <user> v<id> [label]` to clients in the same document |
| `VERSIONS` | `VERSIONS <count>` then the version tree, one version per line |
| `DIFF <a> [b]` | `DIFF v<a> <v<b> or current> +<added> -<removed>` then `- <line> <text>` / `+ <line> <text>` |
| `RESTORE <v>` | `APPLY` messages for each changed line, then `RESTORED <user> v<v> rev <n> (...)` |
| `NEW <name>` | creates the document, then `OPENED <name> rev <n>` and its text (as for `GET`) |
| `OPEN <name>` | `OPENED <name> rev <n>` and the document's text |
| `LIST` | `DOCS <count>` then one `<name> <lines> lines, rev <rev>` per document |
| `HISTORY [n]` | `HISTORY <count>` then up to n changes (default 10, max 100), newest first |
| `LOGIN <name> [<password>]` | `WELCOME <name>`; others in the document get `RENAME <old> <new>`. For a protected name without its password: `ERR password needed for '<name>'` |
| `REGISTER <password>` | `REGISTERED <name>`: protects your current name. 8-128 characters, no spaces |
| `PASSWD <old> <new>` | `PASSWORD changed` |
| `SHARE <user\|everyone> <none\|read\|edit>` | `SHARED <document> <user> <level>` (owner only). Clients in the document whose access changes get `ACCESS <none\|read\|edit> <document>`; after `none` they receive nothing more about it and must `OPEN` another |
| `SHARES` | `SHARES <count>` then one `<user> <owner\|edit\|read\|none>` per line |
| `CLAIM` | `CLAIMED <document>` and `ACCESS owner <document>` |
| `RENAME <name>` | `RENAMED <old> <new>` to clients in the document (owner only) |
| `GIVE <user>` | `GAVE <document> <user>` (owner only); the new owner gets `ACCESS owner <document>`, you `ACCESS edit <document>` |
| `DELETE <name>` | `DELETED <name> <user>` to clients in the document (owner only, the open document), who then have no access; you then get `OPENED default ...` |
| `SESSION <id>` | `SESSION ok`. Names this editor session (1-64 letters, digits, `_`, `-`, `.`; use a random one). Any older connection with the same id is closed, and its edits are no longer accepted |
| `RESUME` | `RESUME <rev>`, then the document as for `GET`. `<rev>` is the revision of this session's last `@<rev>` edit in this document (0 if none), so a client that lost its connection can tell whether its last edit was applied. Also works after a server restart |
| `WHO` | `USERS <count>` then one `<user> line <n>` per person in the document |
| `CURSOR <line>` | others in the document get `CURSOR <user> <line>` |
| `BLAME` | `BLAME <count>` then `<line> <author> <date> <time> \| <text>` for every line |
| `GET` | `DOC <line count> rev <rev>` followed by the document |
| `PRINT` | prints the document on the server console |
| `AUTOCOMPLETE <prefix>` | `SUGGEST w1,w2,...` (up to 5) |
| `AUTOCORRECT <word>` | `CORRECT w1,w2,...` (up to 3) |

Errors come back to the sender only as `ERR <reason>`.

The server queues messages for each client and sends them from a separate thread, so a client
that reads slowly never holds up anyone else. A client that falls more than 4 MB behind is disconnected.

On connecting, the server sends `WELCOME <guest name>`, then `OPENED default ...` with the text.
Others in a document receive `JOIN <user>` and `LEAVE <user>` as people arrive and go.

The client also supports `COR <word>` (autocorrect using its local dictionary) and `QUIT`.
Text that is not a command is not sent; the client shows completions for its last word instead.

## Current limitations

- A whole-line edit (`DEL`, `UPD`, or `UNDO`/`REDO`/`RESTORE`) of a line that someone is splitting
  or joining at that moment makes that person's editor reload the document. Nothing typed is
  lost, but the merge is worked out by comparing texts, so it can place text differently than a
  live merge would. The same goes for merging after a lost connection. Unsent whole-line edits
  (Ctrl+K) that clash are then sent character by character, so `HISTORY` and `UNDO` see many
  small changes instead of one.
- If the editor and the server are both stopped before the editor has reconnected, its unsent
  changes are gone: they are not saved to disk.
- Two `UPD`s of the same line are resolved by keeping the later one.
- The server learns new words for autocomplete only from whole-line edits (`INS`, `UPD`), so
  half-typed words don't end up in the dictionary.
- After a crash, undo entries can't follow typing done since they were last saved, because
  the change log stores it as whole-line updates. An entry for typing on such a line keeps
  its column, and `UNDO` says it can't be undone if the text no longer matches there. An
  entry for an Enter or a join on such a line is skipped. After a normal stop, all entries
  are saved as they are.
- `DIFF` refuses very large changes (over about 4 million line pairs after skipping the common
  beginning and end); `RESTORE` then replaces every line instead.
- A deleted document is gone for good: there is no bin to restore it from.
- Document names are not secret: opening a private one says `ERR no access`, not that it doesn't exist.
- Whoever runs the server can read everything in its database.
- The first connection to a server is trusted without proof, as with SSH: compare the fingerprint
  shown with the one the server printed. Servers are remembered by IP address and port, so a
  server that moves to another address is new again.
- The server's certificate is self-signed; certificates from an authority (Let's Encrypt, say) can
  be used with `-c`/`-k`, but clients still check the key as above, not the authority.
- Lines written before user names existed have no author in `BLAME` (shown as `-`).


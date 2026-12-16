# CollabWrite-C
CollabWrite-C: Real-Time Collaborative Editor in C, aims to build a lightweight
collaborative text editor that allows multiple users to edit a shared document in real time over a LAN.
Unlike existing large-scale solutions such as Google Docs, this project focuses on implementing the
core mechanisms—text editing structures, networking, and synchronisation—completely in C for
educational and experimental use. The editor uses efficient data structures (linked lists, stacks, buffers, tries)
to handle text modifications, provides undo/redo capabilities, and keeps every client consistent by having the
server apply all edits in a single order under a lock (Operational Transformation is planned). By integrating socket
programming, POSIX threads, and synchronisation primitives, the system supports multiple users
editing simultaneously while preserving correctness. The project blends theoretical data structure
concepts with practical system-level programming to create a functional collaborative tool that
demonstrates how real-time editors work under the hood.

## Build

Requires a C compiler, POSIX threads and SQLite 3 (macOS or Linux).
macOS ships SQLite; on Debian/Ubuntu install it with `sudo apt install libsqlite3-dev`.

```bash
make            # builds ./server and ./client
make tsan       # build with ThreadSanitizer (finds data races)
make asan       # build with AddressSanitizer (finds memory bugs)
make clean
```

## Run

Run both from the project root so they find `SourceCode/words.txt`.

```bash
./server                    # listens on port 12345
./server -d notes.db -w SourceCode/words.txt   # pick the database / dictionary
./client                    # connects to 127.0.0.1
./client 192.168.1.20       # connects to another machine on the LAN
```

Stop the server with Ctrl+C.

## Documents and storage

The server keeps any number of named documents in a SQLite database (`collabwrite.db` by default).
Every edit is saved before it is shown to anyone, so documents survive a server restart.

- Each client has one document open at a time; edits are only sent to clients with the same document open.
- A new connection starts in the document called `default`.
- `NEW <name>` creates a document and `OPEN <name>` switches to one; the server replies with its full text.
- Every change (including undo and redo) is logged with its author and time; `HISTORY` shows the latest ones.

Tables: `documents` (name, revision), `lines` (current text, one row per line) and
`operations` (the change log). You can inspect them with `sqlite3 collabwrite.db`.

## Protocol

Each command is one line of text ending in `\n`. Positions are 0-based line numbers.
Document names are 1-64 letters, digits, `_`, `-` or `.`.

| Client sends | Server reply |
|---|---|
| `INS <pos> <text>` | `APPLY INS <pos> <text>` to clients in the same document |
| `DEL <pos>` | `APPLY DEL <pos>` to clients in the same document |
| `UPD <pos> <text>` | `APPLY UPD <pos> <text>` to clients in the same document |
| `UNDO` / `REDO` | the resulting change as `APPLY INS/DEL/UPD ...` to clients in the same document |
| `SNAP` | `SNAPSHOT v<id>` to clients in the same document |
| `NEW <name>` | creates the document, then `OPENED <name> rev <n>` and its text (as for `GET`) |
| `OPEN <name>` | `OPENED <name> rev <n>` and the document's text |
| `LIST` | `DOCS <count>` then one `<name> <lines> lines, rev <rev>` per document |
| `HISTORY [n]` | `HISTORY <count>` then up to n changes (default 10, max 100), newest first |
| `GET` | `DOC <line count>` followed by the document |
| `PRINT` | prints the document on the server console |
| `AUTOCOMPLETE <prefix>` | `SUGGEST w1,w2,...` (up to 5) |
| `AUTOCORRECT <word>` | `CORRECT w1,w2,...` (up to 3) |

Errors come back to the sender only as `ERR <reason>`.

The client also supports `COR <word>` (autocorrect using its local dictionary) and `QUIT`.
Text that is not a command is not sent; the client shows completions for its last word instead.

## Current limitations

- Edits are whole lines, and conflicting edits are not transformed: if two users edit based on
  an old view of the document, the second edit applies to the line that is now at that position.
- Undo/redo history is shared by all users.
- Undo/redo history and `SNAP` versions are kept in memory and are lost on restart
  (the text itself and the `HISTORY` log are saved).
- Edits are attributed to the client's IP address and port until user names are added.


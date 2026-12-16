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

Requires a C compiler and POSIX threads (macOS or Linux).

```bash
make            # builds ./server and ./client
make tsan       # build with ThreadSanitizer (finds data races)
make asan       # build with AddressSanitizer (finds memory bugs)
make clean
```

## Run

Run both from the project root so they find `SourceCode/words.txt`.

```bash
./server                    # listens on port 12345; optional arg: dictionary path
./client                    # connects to 127.0.0.1
./client 192.168.1.20       # connects to another machine on the LAN
```

Stop the server with Ctrl+C.

## Protocol

Each command is one line of text ending in `\n`. Positions are 0-based line numbers.

| Client sends | Server reply |
|---|---|
| `INS <pos> <text>` | `APPLY INS <pos> <text>` to every client |
| `DEL <pos>` | `APPLY DEL <pos>` to every client |
| `UPD <pos> <text>` | `APPLY UPD <pos> <text>` to every client |
| `UNDO` / `REDO` | the resulting change as `APPLY INS/DEL/UPD ...` to every client |
| `SNAP` | `SNAPSHOT v<id>` to every client |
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
- The document lives in memory only and is lost when the server stops.


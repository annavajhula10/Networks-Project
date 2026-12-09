# CS 4390 P2P File Sharing Project

A multi-threaded BitTorrent-style peer-to-peer file sharing system written in C using POSIX sockets and `pthreads`.

## Files
- [tracker.c](tracker.c): Multi-threaded tracker server managing `.track` metadata files (`REQ LIST`, `GET`, `createtracker`, `updatetracker`) and pruning dead peers.
- [peer.c](peer.c): Multi-threaded peer with a chunk server thread (`<= 1024` bytes/chunk), periodic `updatetracker` + resume thread, parallel `dl_worker` segment downloader (`131072`-byte segments, newest-peer-first), `cache/` resume state, and interactive CLI.
- [common.h](common.h): Shared socket I/O (`sendall`, `recvall`, `recvline`), timeouts, message trimming, and config file parsing.
- [md5.c](md5.c) / [md5.h](md5.h): Self-contained RFC 1321 MD5 implementation.
- [makefile](makefile): Builds `tracker` and `peer1/peer`, `peer2/peer`, `peer3/peer`.
- [run_demo.sh](run_demo.sh): Fast 3-peer local verification script.
- [run_final_demo.sh](run_final_demo.sh): Timed 13-peer demo script (`FAST=1 ./run_final_demo.sh` for shortened timers).

## Build
```bash
make
```

## Configuration
- **Tracker (`sconfig` in tracker directory):**
  1. Listen port (e.g., `3490`)
  2. Tracker directory (e.g., `torrents`)
  3. Dead-peer timeout in seconds (e.g., `1800`)
- **Each Peer (`clientThreadConfig.cfg` and `serverThreadConfig.cfg` in peer directory):**
  - `clientThreadConfig.cfg`: line 1 = tracker port, line 2 = tracker IP, line 3 = update interval (seconds, e.g., `300` or `900`)
  - `serverThreadConfig.cfg`: line 1 = peer listen port (e.g., `2001`), line 2 = shared folder (e.g., `shared`)

## Running Across 4 Machines
1. **Tracker (Machine 1):**
   ```bash
   ./tracker
   ```
2. **Peers (Machines 2, 3, 4 — each in its own folder if sharing NFS home):**
   ```bash
   PEER_ID=Peer1 ./peer
   ```
3. **Interactive Commands (`PeerX>`):**
   - `createtracker <file> <desc>` — register a complete file in `shared/` with the tracker
   - `list` — list all available files (`<REQ LIST>`)
   - `get <file>` — download `<file>.track`, fetch segments in parallel from peers, verify MD5, and update tracker
   - `updatetracker <file> <start> <end>` — send a manual tracker update
   - `send <raw_msg>` — send a raw protocol string (e.g., `send <REQ LIST>`, `send <GET file.track>`)
   - `status` / `help` / `quit`

## References
- Brian "Beej" Hall, *Beej's Guide to Network Programming Using Internet Sockets* (partial `send()` / socket setup patterns).
- R. Rivest, *RFC 1321: The MD5 Message-Digest Algorithm*.

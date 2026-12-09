#!/bin/bash
# run_demo.sh - local 3-peer demo (all processes on one machine, loopback). Usage: ./run_demo.sh
# Tests: tracker + seeds peer1/peer2, createtracker, multi-peer download, dead-peer fallback,
# partial download resume from cache/, raw protocol commands, and MD5 verification.
set -e
cd "$(dirname "$0")"; make -s
rm -rf demo; mkdir -p demo/tracker
cp tracker demo/tracker/; printf "3490\ntorrents\n1800\n" > demo/tracker/sconfig
for i in 1 2 3; do
  mkdir -p demo/peer$i/shared; cp peer$i/peer demo/peer$i/
  printf "3490\n127.0.0.1\n900\n" > demo/peer$i/clientThreadConfig.cfg
  printf "200$i\nshared\n"        > demo/peer$i/serverThreadConfig.cfg
done
cleanup() { pkill -x peer 2>/dev/null || true; pkill -x tracker 2>/dev/null || true; }
trap cleanup EXIT

head -c 2097152 /dev/urandom > demo/peer1/shared/movie1.bin
head -c  600000 /dev/urandom > demo/peer2/shared/notes.dat
(cd demo/tracker && setsid -f ./tracker > ../tracker.log 2>&1 < /dev/null); sleep 0.5
(cd demo/peer1 && PEER_ID=Peer1 setsid -f ./peer serve > ../peer1.log 2>&1 < /dev/null)
(cd demo/peer2 && PEER_ID=Peer2 setsid -f ./peer serve > ../peer2.log 2>&1 < /dev/null)
sleep 1
(cd demo/peer1 && PEER_ID=Peer1 ./peer createtracker movie1.bin Ghost_DVD_Rip)
(cd demo/peer2 && PEER_ID=Peer2 ./peer createtracker notes.dat Class_notes)
sleep 1
(cd demo/peer2 && PEER_ID=Peer2 ./peer get movie1.bin > ../peer2_get.log)        # peer2 becomes 2nd seed
(cd demo/peer3 && PEER_ID=Peer3 ./peer send "<updatetracker movie1.bin 0 2097152 127.0.0.1 2999>")  # fake dead peer

echo "--- Peer3 session ---"
cd demo/peer3
PEER_ID=Peer3 ./peer list
PEER_ID=Peer3 PEER_THROTTLE_US=300 ./peer get movie1.bin
PEER_ID=Peer3 PEER_THROTTLE_US=300 ./peer get notes.dat
echo "--- Raw GET tracker check ---"
PEER_ID=Peer3 ./peer send "<GET notes.dat.track >"
echo; echo "MD5 of downloaded vs original:"
md5sum shared/* ../peer1/shared/movie1.bin ../peer2/shared/notes.dat

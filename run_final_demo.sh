#!/bin/bash
# run_final_demo.sh - timed 13-peer starter script matching Project Final Demo Guidelines:
#   t = 0s  : start tracker + Peer1 (small file) + Peer2 (large file), createtracker
#   t = 30s : start Peer3..Peer8 (list + get both files)
#   t = 90s : start Peer9..Peer13 (list + get both files), then terminate Peer1 & Peer2
# Optional env: FAST=1 scales waits (30s->3s, 90s->9s) and skips throttling for quick testing.
set -e
cd "$(dirname "$0")"; make -s
T1=30; T2=60; THROTTLE=400
if [ "${FAST:-0}" = "1" ]; then T1=3; T2=6; THROTTLE=0; fi

rm -rf demo_final; mkdir -p demo_final/tracker
cp tracker demo_final/tracker/; printf "3490\ntorrents\n1800\n" > demo_final/tracker/sconfig

for i in $(seq 1 13); do
  mkdir -p demo_final/peer$i/shared
  cp peer1/peer demo_final/peer$i/
  printf "3490\n127.0.0.1\n900\n" > demo_final/peer$i/clientThreadConfig.cfg
  printf "$((2000 + i))\nshared\n" > demo_final/peer$i/serverThreadConfig.cfg
done

cleanup() { pkill -x peer 2>/dev/null || true; pkill -x tracker 2>/dev/null || true; }
trap cleanup EXIT

# Small file on Peer1, large file on Peer2 (at t=0, tracker directory torrents/ is empty)
head -c  262144 /dev/urandom > demo_final/peer1/shared/small.txt
head -c 4194304 /dev/urandom > demo_final/peer2/shared/large.bin

echo "[t=0s] Starting tracker, Peer1, and Peer2..."
(cd demo_final/tracker && setsid -f ./tracker > ../tracker.log 2>&1 < /dev/null); sleep 0.5
(cd demo_final/peer1 && PEER_ID=Peer1 setsid -f ./peer serve > ../peer1.log 2>&1 < /dev/null)
P1_PID=$(pgrep -n -f "demo_final/peer1/peer" || true)
(cd demo_final/peer2 && PEER_ID=Peer2 setsid -f ./peer serve > ../peer2.log 2>&1 < /dev/null)
P2_PID=$(pgrep -n -f "demo_final/peer2/peer" || true)
sleep 1

(cd demo_final/peer1 && PEER_ID=Peer1 ./peer createtracker small.txt Small_Sample_File)
(cd demo_final/peer2 && PEER_ID=Peer2 ./peer createtracker large.bin Large_Sample_File)

sleep "$T1"
echo "[t=${T1}s] Starting Peer3..Peer8 (list + get both files)..."
for i in $(seq 3 8); do
  (
    cd "demo_final/peer$i"
    PEER_ID="Peer$i" ./peer list > "../peer${i}.log" 2>&1
    PEER_ID="Peer$i" PEER_THROTTLE_US="$THROTTLE" ./peer get small.txt >> "../peer${i}.log" 2>&1
    PEER_ID="Peer$i" PEER_THROTTLE_US="$THROTTLE" ./peer get large.bin >> "../peer${i}.log" 2>&1
    PEER_ID="Peer$i" ./peer serve >> "../peer${i}.log" 2>&1
  ) &
done

sleep "$T2"
echo "[t=$((T1 + T2))s] Starting Peer9..Peer13 (list + get both files) and terminating Peer1 & Peer2..."
WAIT_PIDS=""
for i in $(seq 9 13); do
  (
    cd "demo_final/peer$i"
    PEER_ID="Peer$i" ./peer list > "../peer${i}.log" 2>&1
    PEER_ID="Peer$i" PEER_THROTTLE_US="$THROTTLE" ./peer get small.txt >> "../peer${i}.log" 2>&1
    PEER_ID="Peer$i" PEER_THROTTLE_US="$THROTTLE" ./peer get large.bin >> "../peer${i}.log" 2>&1
  ) &
  WAIT_PIDS="$WAIT_PIDS $!"
done

if [ -n "$P1_PID" ]; then kill "$P1_PID" 2>/dev/null || true; fi
echo "Peer1 terminated"
if [ -n "$P2_PID" ]; then kill "$P2_PID" 2>/dev/null || true; fi
echo "Peer2 terminated"

wait $WAIT_PIDS
echo "MD5 verification (Peer13 vs originals):"
md5sum demo_final/peer1/shared/small.txt demo_final/peer13/shared/small.txt \
       demo_final/peer2/shared/large.bin demo_final/peer13/shared/large.bin

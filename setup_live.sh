#!/bin/bash
# setup_live.sh - prepares live_demo/{tracker,peer1,peer2,peer3} for a 4-machine demo.
# Usage: ./setup_live.sh <TRACKER_IP>
# If run on the tracker machine with no argument, auto-detects primary IPv4 address.
set -e
cd "$(dirname "$0")"

TRACKER_IP="${1:-}"
if [ -z "$TRACKER_IP" ]; then
  TRACKER_IP="$(hostname -I 2>/dev/null | awk '{print $1}')"
fi
if [ -z "$TRACKER_IP" ]; then
  echo "Usage: $0 <TRACKER_IP>"
  exit 1
fi

echo "Building tracker and peer binaries..."
make -s

rm -rf live_demo
mkdir -p live_demo/tracker/torrents
cp tracker live_demo/tracker/
printf "3490\ntorrents\n1800\n" > live_demo/tracker/sconfig

for i in 1 2 3; do
  mkdir -p "live_demo/peer$i/shared" "live_demo/peer$i/cache"
  cp "peer$i/peer" "live_demo/peer$i/"
  printf "3490\n%s\n300\n" "$TRACKER_IP" > "live_demo/peer$i/clientThreadConfig.cfg"
  printf "200%d\nshared\n" "$i"        > "live_demo/peer$i/serverThreadConfig.cfg"
done

# Pre-create sample files on Peer1 and Peer2 (Peer3 starts empty to download them)
head -c 524288 /dev/urandom > live_demo/peer1/shared/movie1.bin
head -c 262144 /dev/urandom > live_demo/peer2/shared/notes.dat
printf "CS 4390 P2P live demo test file\n" > live_demo/peer2/shared/hello.txt

echo
echo "Live demo folders ready in live_demo/ (Tracker IP = $TRACKER_IP, Port = 3490):"
echo "  Machine 1 (Tracker): cd $(pwd)/live_demo/tracker && ./tracker"
echo "  Machine 2 (Peer1)  : cd $(pwd)/live_demo/peer1   && PEER_ID=Peer1 ./peer"
echo "  Machine 3 (Peer2)  : cd $(pwd)/live_demo/peer2   && PEER_ID=Peer2 ./peer"
echo "  Machine 4 (Peer3)  : cd $(pwd)/live_demo/peer3   && PEER_ID=Peer3 ./peer"

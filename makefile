# makefile - builds the tracker and the three simulated peers (peer1, peer2, peer3)
CC      = gcc
CFLAGS  = -Wall -Wextra -O2 -pthread

all: tracker peers

tracker: tracker.c md5.c md5.h common.h
	$(CC) $(CFLAGS) -o tracker tracker.c md5.c

peers: peer.c md5.c md5.h common.h
	mkdir -p peer1 peer2 peer3
	$(CC) $(CFLAGS) -o peer1/peer peer.c md5.c
	cp peer1/peer peer2/peer
	cp peer1/peer peer3/peer

clean:
	rm -f tracker peer1/peer peer2/peer peer3/peer

distclean: clean
	rm -rf demo demo_final live_demo torrents cache

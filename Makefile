CC = gcc
CFLAGS = -Wall -D_FILE_OFFSET_BITS=64 `pkg-config fuse3 --cflags`
LDFLAGS = `pkg-config fuse3 --libs`

mini_unionfs: src/unionfs.c
	$(CC) $(CFLAGS) src/unionfs.c -o mini_unionfs $(LDFLAGS)

clean:
	rm -f mini_unionfs
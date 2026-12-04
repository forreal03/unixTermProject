CC = gcc
CFLAGS = -std=gnu99 -Wall -Wextra -O2

.PHONY: all clean

all: smon load memhog hog z

smon: smon.c
	$(CC) $(CFLAGS) -o smon smon.c -lkstat

load: load.c
	$(CC) $(CFLAGS) -o load load.c

memhog: memhog.c
	$(CC) $(CFLAGS) -o memhog memhog.c

hog: hog.c
	$(CC) $(CFLAGS) -o hog hog.c

z: z.c
	$(CC) $(CFLAGS) -o z z.c

clean:
	rm -f smon load memhog hog z

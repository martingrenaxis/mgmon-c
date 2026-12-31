# MG Monitor - 6809 emulator
# Build with: make
# Clean with: make clean

CC      = gcc
CFLAGS  = -std=c99 -Wall -Wextra -Wpedantic

SRCS    = mgmon.c asm09.c dis09.c sim09.c sim00.c flex.c
TARGET  = mgmon

$(TARGET): $(SRCS) flexdata.h flex.h mgmon.h asm09.h typedef.h
	$(CC) $(CFLAGS) -o $(TARGET) $(SRCS)

# FLEX and the disk that "flex" has in drive 0, as C arrays
flexdata.h: mg-flex.dsk flex.s1
	(xxd -i mg-flex.dsk; xxd -i flex.s1) > flexdata.h

clean:
	rm -f $(TARGET) flexdata.h

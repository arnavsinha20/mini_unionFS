# Makefile for Mini-UnionFS

CC      = gcc
CFLAGS  = $(shell pkg-config --cflags fuse) -Wall -g -Wno-format-truncation
LDFLAGS = $(shell pkg-config --libs fuse)
TARGET  = mini_unionfs
SRC     = mini_unionfs.c

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $(TARGET) $(SRC) $(LDFLAGS)

clean:
	rm -f $(TARGET)

.PHONY: all clean

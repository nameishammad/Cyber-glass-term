CC = gcc
PKG = pkg-config
CFLAGS = $(shell $(PKG) --cflags gtk+-3.0) -Wall -O2
LIBS = $(shell $(PKG) --libs gtk+-3.0)

TARGET = nexus-monitor
SRC = main.c

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(SRC) -o $(TARGET) $(CFLAGS) $(LIBS)

run: all
	./$(TARGET)

clean:
	rm -f $(TARGET)

.PHONY: all run clean

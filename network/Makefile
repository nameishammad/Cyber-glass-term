CC = gcc
CFLAGS = `pkg-config --cflags gtk+-3.0` -Wall -O2
LIBS = `pkg-config --libs gtk+-3.0` -lm
TARGET = network

all: $(TARGET)

$(TARGET): main.c
	$(CC) main.c -o $(TARGET) $(CFLAGS) $(LIBS)

run: $(TARGET)
	./$(TARGET)

clean:
	rm -f $(TARGET)

.PHONY: all run clean
